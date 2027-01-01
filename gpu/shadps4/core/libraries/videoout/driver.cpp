// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cmath>
#include <vector>
#include <chrono>
#include <thread>
#include <cstdio>
#include <time.h>
#include <sys/resource.h>
#include <cstring>
#include <string>
#include <fmt/format.h>
#include <dirent.h>
#include <unistd.h>
#include "common/assert.h"
#include "bbport_tex_home.h"
#include "bbport_adpf.h"
#include "bbport_toggles.h"
#include "bbport_guest_memory.h"
#include "bbport_uma.h"
#include "bbport_fault.h"
#include "bbport_heap_sites.h"
#include "bbport_wait_trace.h"
#include "video_core/renderer_vulkan/vk_frame_capture.h"
#include "video_core/buffer_cache/buffer.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "bbport_live.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/kernel/equeue.h"

extern "C" void runtime_sleep_stats(uint64_t* calls, uint64_t* ns);
extern "C" void runtime_wait_report(double frames);
#include "video_core/page_manager.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_breadcrumbs.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_frame_latency.h"
#include "video_core/renderer_vulkan/vk_presenter.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Vulkan {
extern std::atomic<u64> g_bb_compile_ns;
extern std::atomic<u32> g_bb_compiles;
} // namespace Vulkan

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    main_port.resolution.full_width = width;
    main_port.resolution.full_height = height;
    main_port.resolution.pane_width = width;
    main_port.resolution.pane_height = height;
    const char* separate = std::getenv("BB_PRESENT_THREAD");
    separate_swap = !(separate && separate[0] == '0');
    if (separate_swap) {
        swap_thread = std::jthread([&](std::stop_token token) { SwapThread(token); });
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

void VideoOutDriver::RunPresenter(std::function<void()> work, bool if_idle) {
    if (!separate_swap) {
        work();
        return;
    }
    {
        std::scoped_lock lock{swap_mutex};
        if (if_idle && (swap_busy || !swap_queue.empty())) {
            return; // a redraw of the last frame is pointless while frames are queued
        }
        if (!if_idle) {
            Vulkan::FrameLatency::NoteQueueDepth(static_cast<u32>(swap_queue.size()) + (swap_busy ? 1 : 0));
        }
        swap_queue.push_back(std::move(work));
    }
    swap_cv.notify_one();
}

void VideoOutDriver::SwapThread(std::stop_token token) {
    Common::SetCurrentThreadName("bb:Present");
    using Clock = std::chrono::steady_clock;
    // With frame generation the frames of a flip go to the screen one by one (Presenter::HandOver). Only
    // this thread may do that: the presenter's screen buffers belong to the thread that presents.
    auto due = Clock::time_point::max();
    while (true) {
        std::function<void()> work;
        {
            std::unique_lock lock{swap_mutex};
            const auto queued = [this] { return !swap_queue.empty(); };
            const bool waiting = due != Clock::time_point::max();
            swap_busy = waiting; // (no redraw of the last frame in between)
            if (waiting) {
                swap_cv.wait_until(lock, token, due, queued);
            } else {
                swap_cv.wait(lock, token, queued);
            }
            if (token.stop_requested()) {
                return;
            }
            if (!swap_queue.empty()) {
                work = std::move(swap_queue.front());
                swap_queue.pop_front();
                swap_busy = true;
            }
        }
        if (work) {
            work();
        } else {
            presenter->HandOver();
        }
        due = presenter->HandOverDue();
    }
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params) {
    if (main_port.is_open) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }
    main_port.is_open = true;
    liverpool->SetVoPort(&main_port);
    return 1;
}

void VideoOutDriver::Close(s32 handle) {
    std::scoped_lock lock{mutex};

    // Mark as closed
    main_port.is_open = false;
    main_port.flip_rate = 0;
    main_port.prev_index = -1;
    for (auto& n : main_port.flips_in_flight) {
        n.store(0);
    }

    // Clear port information
    std::memset(main_port.buffer_labels.data(), 0, sizeof(main_port.buffer_labels));
    std::memset(main_port.groups.data(), 0, sizeof(main_port.groups));
    std::memset(&main_port.vblank_status, 0, sizeof(main_port.vblank_status));
    main_port.flip_status = FlipStatus{};

    // Re-initialize buffers
    std::memset(main_port.buffer_slots.data(), 0, sizeof(main_port.buffer_slots));
    for (auto& buffer : main_port.buffer_slots) {
        buffer.group_index = -1;
    }

    // Clear events
    for (auto event : main_port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.flip_events.clear();
    for (auto event : main_port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    main_port.vblank_events.clear();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle != 1) [[unlikely]] {
        return nullptr;
    }
    return &main_port;
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };
        Vulkan::FrameCapture::AddDisplayBuffer(address);

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->flips_in_flight[startIndex + i].store(0);
        port->SignalVoLabel();

        presenter->RegisterVideoOutSurface(group, address);
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

/// bbport: memory per statistics window: the kernel's count for the game (VRAM and GTT of its
/// DRM clients, RSS) and the parts we know of. GTT holds the game's direct memory (fixed).
static void PrintMemory() {
    u64 vram_kib = 0, gtt_kib = 0;
    std::vector<u64> clients;
    if (DIR* dir = opendir("/proc/self/fdinfo")) {
        while (const dirent* entry = readdir(dir)) {
            char path[64];
            std::snprintf(path, sizeof(path), "/proc/self/fdinfo/%s", entry->d_name);
            FILE* file = std::fopen(path, "r");
            if (!file) {
                continue;
            }
            char line[160];
            bool drm = false;
            unsigned long long client = 0, vram = 0, gtt = 0;
            while (std::fgets(line, sizeof(line), file)) {
                drm |= std::strncmp(line, "drm-driver:", 11) == 0;
                std::sscanf(line, "drm-client-id: %llu", &client);
                std::sscanf(line, "drm-memory-vram: %llu", &vram);
                std::sscanf(line, "drm-memory-gtt: %llu", &gtt);
            }
            std::fclose(file);
            // Duplicated descriptors share a client.
            if (drm && std::find(clients.begin(), clients.end(), client) == clients.end()) {
                clients.push_back(client);
                vram_kib += vram;
                gtt_kib += gtt;
            }
        }
        closedir(dir);
    }
    unsigned long long size_pages = 0, rss_pages = 0;
    if (FILE* statm = std::fopen("/proc/self/statm", "r")) {
        if (std::fscanf(statm, "%llu %llu", &size_pages, &rss_pages) != 2) {
            rss_pages = 0;
        }
        std::fclose(statm);
    }
    const u64 rss = u64(rss_pages) * u64(sysconf(_SC_PAGESIZE));
    const u64 device = BbStats::device_alloc_bytes.load() - BbStats::device_free_bytes.load();
    u64 vma_blocks = 0, vma_used = 0;
    Vulkan::VmaDeviceUsage(vma_blocks, vma_used);
    char fifo_text[160] = "";
    if (BbStats::vram_copy_queue.load()) {
        std::snprintf(fifo_text, sizeof(fifo_text),
                      "; VRAM copy FIFO: %llu queued, %llu MiB of copies, %llu returned",
                      (unsigned long long)BbStats::vram_copy_queue_length.load(),
                      (unsigned long long)(BbStats::vram_copy_bytes.load() >> 20),
                      (unsigned long long)BbStats::vram_copies_returned.load());
    }
    // bbport arena repack (BufferCache::RepackResidency): cumulative.
    char repack_text[160] = "";
    if (BbStats::arena_repack_on.load()) {
        std::snprintf(repack_text, sizeof(repack_text),
                      "; arena repack: %llu MiB of copies moved, %llu chunks emptied, %llu chunks freed",
                      (unsigned long long)(BbStats::arena_repack_moved_bytes.load() >> 20),
                      (unsigned long long)BbStats::arena_repack_emptied.load(),
                      (unsigned long long)BbStats::residency_chunks_freed.load());
    }
    std::printf("Memory: VRAM %llu MiB, GTT %llu MiB, RSS %llu MiB; Vulkan memory %llu MiB "
                "allocated (VMA blocks %llu MiB, %llu MiB of them used); Vulkan images %llu MiB; "
                "cached images %llu MiB in %llu; guest blocks in VRAM %llu MiB allocated, "
                "%llu MiB of it unused (%llu MiB moved back idle, %llu MiB unmapped, %llu MiB freed; %llu chunks, %llu emptied, blocks kept: %llu GPU-written, %llu not direct memory); texture collector: usage %llu MiB, starts at %llu MiB, %llu images freed, %llu GPU-written kept%s%s\n",
                (unsigned long long)(vram_kib >> 10), (unsigned long long)(gtt_kib >> 10),
                (unsigned long long)(rss >> 20), (unsigned long long)(device >> 20),
                (unsigned long long)(vma_blocks >> 20), (unsigned long long)(vma_used >> 20),
                (unsigned long long)(BbStats::vk_image_bytes.load() >> 20),
                (unsigned long long)(BbStats::live_image_bytes.load() >> 20),
                (unsigned long long)BbStats::live_images.load(),
                (unsigned long long)(BbStats::residency_alloc_bytes.load() >> 20),
                (unsigned long long)(BbStats::residency_unused_bytes.load() >> 20),
                (unsigned long long)(BbStats::vram_idle_bytes.exchange(0) >> 20),
                (unsigned long long)(BbStats::vram_unmapped_bytes.exchange(0) >> 20),
                (unsigned long long)(BbStats::vram_chunks_freed_bytes.exchange(0) >> 20),
                (unsigned long long)BbStats::residency_chunk_count.load(),
                (unsigned long long)BbStats::evacuations.exchange(0),
                (unsigned long long)BbStats::evac_kept_gpu.exchange(0),
                (unsigned long long)BbStats::evac_kept_other.exchange(0),
                (unsigned long long)(BbStats::gc_used_bytes.load() >> 20),
                (unsigned long long)(BbStats::gc_trigger_bytes.load() >> 20),
                (unsigned long long)BbStats::gc_freed_images.exchange(0),
                (unsigned long long)BbStats::gc_kept_images.exchange(0), fifo_text, repack_text);
    // bbport: what holds the Vulkan memory that is not images (the texture collector's usage
    // counts all of it).
    std::printf("Vulkan buffers: %s\n", VideoCore::DescribeBufferKinds().c_str());
}

/// bbport: where the memory goes, every ~10 s with BB_FRAME_STATS (phase 1 of the unified memory plan):
/// Vulkan images, arena residency (VRAM/arena blocks), staging pool, direct memory chunks, and the
/// kernel's own count for the process. From /proc/self/status: counters the kernel keeps. Pss, shared and private dirty
/// need /proc/self/smaps_rollup, which walks every page (4 GB on the Thor: 110 ms) holding the process's memory map, and every
/// mprotect of the game waits for it: one frame of 90 to 145 ms every 10 s. Only with BB_MEMORY_PSS=1.
static void PrintMemorySplit() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    const auto now = Clock::now();
    if (last != Clock::time_point{} && now - last < std::chrono::seconds(10)) {
        return;
    }
    last = now;
    {
        // bbport: the process's memory mappings against the kernel's limit (vm.max_map_count). At the
        // limit every mmap fails: the driver's own (vkQueueSubmit -> VK_ERROR_MEMORY_MAP_FAILED, seen
        // with unified memory on the Thor) and the game's. Page protections split mappings.
        unsigned long long maps = BbUma::Maps::Estimate(), limit = 0; // counted every 2 s on a thread of its own
        if (FILE* file = maps ? nullptr : std::fopen("/proc/self/maps", "r")) {
            char chunk[65536];
            size_t n;
            while ((n = std::fread(chunk, 1, sizeof(chunk), file)) > 0) {
                maps += static_cast<unsigned long long>(std::count(chunk, chunk + n, '\n'));
            }
            std::fclose(file);
        }
        // An app cannot read /proc/sys/vm/max_map_count on Android: the kernel's default then.
        limit = BbUma::Maps::KernelLimit();
        // BB_UMA: past BB_UMA_MAX_MAPS no new write-trap regions are armed (BbUma::Maps).
        std::string uma_cap;
        if (BbUma::Maps::Estimate() != 0 && BbUma::Maps::Cap() != 0) {
            uma_cap = fmt::format(", UMA arming cap {}{}", BbUma::Maps::Cap(),
                                  BbUma::Maps::Estimate() >= BbUma::Maps::Cap() ? " (reached)" : "");
        }
        std::printf("Memory mappings: %llu of %llu (vm.max_map_count)%s%s\n", maps, limit,
                    uma_cap.c_str(),
                    limit && maps * 10 > limit * 9 ? " -- NEAR THE LIMIT: mmap will start failing" : "");
    }
    unsigned long long rss = 0, anon = 0, file_pages = 0, shmem = 0, swap = 0, kib;
    char line[160];
    if (FILE* file = std::fopen("/proc/self/status", "r")) {
        while (std::fgets(line, sizeof(line), file)) {
            if (std::sscanf(line, "VmRSS: %llu", &kib) == 1) {
                rss = kib;
            } else if (std::sscanf(line, "RssAnon: %llu", &kib) == 1) {
                anon = kib;
            } else if (std::sscanf(line, "RssFile: %llu", &kib) == 1) {
                file_pages = kib;
            } else if (std::sscanf(line, "RssShmem: %llu", &kib) == 1) {
                shmem = kib;
            } else if (std::sscanf(line, "VmSwap: %llu", &kib) == 1) {
                swap = kib;
            }
        }
        std::fclose(file);
    }
    std::string detail;
    static const bool want_pss = EmulatorSettingsImpl::Flag("BB_MEMORY_PSS", false);
    if (FILE* file = want_pss ? std::fopen("/proc/self/smaps_rollup", "r") : nullptr) {
        unsigned long long pss = 0, shared = 0, priv_dirty = 0;
        while (std::fgets(line, sizeof(line), file)) {
            if (std::sscanf(line, "Pss: %llu", &kib) == 1) {
                pss = kib;
            } else if (std::sscanf(line, "Shared_Dirty: %llu", &kib) == 1 ||
                       std::sscanf(line, "Shared_Clean: %llu", &kib) == 1) {
                shared += kib;
            } else if (std::sscanf(line, "Private_Dirty: %llu", &kib) == 1) {
                priv_dirty = kib;
            }
        }
        std::fclose(file);
        detail = fmt::format("; Pss {} MiB, shared {} MiB, private dirty {} MiB (BB_MEMORY_PSS: reading it "
                             "holds the game up)", pss >> 10, shared >> 10, priv_dirty >> 10);
    }
    std::printf("Memory split: images %llu MiB, arena residency %llu MiB, staging %llu MiB, direct "
                "memory chunks %llu MiB%s; process Rss %llu MiB: anon %llu MiB, file %llu MiB, shmem "
                "%llu MiB; swap %llu MiB%s\n",
                (unsigned long long)(BbStats::vk_image_bytes.load() >> 20),
                (unsigned long long)(BbStats::residency_alloc_bytes.load() >> 20),
                (unsigned long long)(BbStats::staging_bytes.load() >> 20),
                (unsigned long long)(BbGuestMemory::ChunkBytes() >> 20),
                BbGuestMemory::Unified() ? " (unified: shared with the GPU)" : "", rss >> 10, anon >> 10,
                file_pages >> 10, shmem >> 10, swap >> 10, detail.c_str());
    {
        const auto mib = [](const std::atomic<std::uint64_t>& v) {
            return (unsigned long long)(v.load(std::memory_order_relaxed) >> 20);
        };
        std::printf("Staging by type: device-local ring %llu / large %llu (held %llu) MiB, host-uncached "
                    "ring %llu / large %llu (held %llu) MiB, host-cached ring %llu / large %llu (held "
                    "%llu) MiB\n",
                    mib(BbStats::staging_ring_bytes[0]), mib(BbStats::staging_large_bytes[0]),
                    mib(BbStats::staging_held_bytes[0]), mib(BbStats::staging_ring_bytes[1]),
                    mib(BbStats::staging_large_bytes[1]), mib(BbStats::staging_held_bytes[1]),
                    mib(BbStats::staging_ring_bytes[2]), mib(BbStats::staging_large_bytes[2]),
                    mib(BbStats::staging_held_bytes[2]));
        std::printf("Staging upload ring: %llu blocks, %llu used in the last 3000 submissions, %llu GPU-busy, "
                    "keep %llu, submission %llu\n",
                    (unsigned long long)BbStats::staging_upload_blocks.load(),
                    (unsigned long long)BbStats::staging_upload_recent.load(),
                    (unsigned long long)BbStats::staging_upload_busy.load(),
                    (unsigned long long)BbStats::staging_keep_blocks.load(),
                    (unsigned long long)BbStats::staging_frame.load());
    }
    if (BbTexHome::Enabled()) {
        // bbport BB_TEX_HOME: textures whose game copy was dropped (docs: "Plan A").
        const auto& c = BbTexHome::counters;
        std::string rebuilt, refused;
        for (std::size_t k = 0; k < BbTexHome::RebuildKinds; ++k) {
            if (const u64 n = c.rebuilt[k].load()) {
                rebuilt += fmt::format("{}{} {}", rebuilt.empty() ? "" : ", ", BbTexHome::RebuildNames[k], n);
            }
        }
        for (std::size_t k = 0; k < BbTexHome::RefusalKinds; ++k) {
            if (const u64 n = c.refused[k].load()) {
                refused += fmt::format("{}{} {}", refused.empty() ? "" : ", ", BbTexHome::RefusalNames[k], n);
            }
        }
        u64 rebuilds = 0;
        for (const auto& n : c.rebuilt) {
            rebuilds += n.load();
        }
        std::printf("Texture home: %llu images, %llu MiB freed (%llu homed so far, %llu re-tiles "
                    "verified; padding kept aside for %llu homes, %llu KiB now); "
                    "rebuilt %llu (%.1f ms total / %.2f ms max; %s; %llu by the GPU thread for others, "
                    "%llu timed out, %llu forgotten); verify failures: texels differ %llu, padding too "
                    "large %llu, tiling holes %llu; refused (looks): %s\n",
                    (unsigned long long)c.homed_images.load(),
                    (unsigned long long)(runtime_memory_homed_pages() * 4096 >> 20),
                    (unsigned long long)c.homes.load(), (unsigned long long)c.verifies.load(),
                    (unsigned long long)c.patched_homes.load(),
                    (unsigned long long)(c.patch_bytes.load() >> 10), (unsigned long long)rebuilds,
                    double(c.rebuild_ns_total.load()) / 1e6, double(c.rebuild_ns_max.load()) / 1e6,
                    rebuilt.empty() ? "none" : rebuilt.c_str(), (unsigned long long)c.forwarded.load(),
                    (unsigned long long)c.timeouts.load(), (unsigned long long)c.lost.load(),
                    (unsigned long long)c.verify_texel_failures.load(),
                    (unsigned long long)c.verify_padding_failures.load(),
                    (unsigned long long)c.verify_hole_failures.load(),
                    refused.empty() ? "none" : refused.c_str());
    }
    if (BbGuestMemory::Uma()) {
        // bbport BB_UMA: the shared granules (the runtime's counters) and what the GPU side did with them.
        const auto runtime = BbGuestMemory::UmaRuntime();
        const auto& uma = BbUma::counters;
        const auto shared_dma = BbUma::SharedDma();
        const auto demote = BbGuestMemory::UmaDemoteRuntime();
        unsigned long long class_refusals = 0;
        for (const auto& count : uma.refused_class) {
            class_refusals += count.load();
        }
        std::printf("UMA: granule %llu KiB, shared %llu granules (%llu MiB), promotions %llu "
                    "(requests %llu, failed %llu), refused: exec %llu busy %llu class %llu image %llu "
                    "size %llu backoff %llu texture-first %llu written %llu cross-granule %llu mapping "
                    "%llu gpu-data %llu "
                    "dynamic %llu maps-cap %llu, dynamic blocks %llu (regions %llu, verify regions "
                    "%llu; armed %llu in %llu regions, trap faults %llu, "
                    "announced writes %llu), "
                    "freeze faults %llu, io waits %llu, promote %.1f ms total / %.1f ms max, granule "
                    "buffer bindings %llu (%llu MiB; verdict memo %llu hits / %llu misses), uma image "
                    "writes %llu, verify %llu checked / %llu mismatches, DMA into shared: %llu "
                    "(%.1f MiB; cpu %llu, gpu %llu), demotions %llu (%llu MiB; released %llu, "
                    "idle-dynamic %llu, idle %llu; non-zero pages kept %llu MiB; retries %llu, given "
                    "up %llu), demote %.1f ms max, re-promotions %llu, refused demoting %llu\n",
                    (unsigned long long)(runtime.granule_bytes >> 10),
                    (unsigned long long)runtime.shared_granules,
                    (unsigned long long)(runtime.shared_bytes >> 20),
                    (unsigned long long)runtime.promotions,
                    (unsigned long long)uma.promote_requests.load(),
                    (unsigned long long)(runtime.promotion_failures + uma.promote_failures.load()),
                    (unsigned long long)runtime.refused_exec, (unsigned long long)runtime.refused_busy,
                    class_refusals, (unsigned long long)uma.refused_image.load(),
                    (unsigned long long)uma.refused_size.load(),
                    (unsigned long long)uma.refused_backoff.load(),
                    (unsigned long long)uma.refused_texture_first.load(),
                    (unsigned long long)uma.refused_written.load(),
                    (unsigned long long)uma.refused_cross.load(),
                    (unsigned long long)uma.refused_mapping.load(),
                    (unsigned long long)uma.refused_gpu_data.load(),
                    (unsigned long long)uma.refused_dynamic.load(),
                    (unsigned long long)uma.refused_maps_cap.load(),
                    (unsigned long long)uma.dynamic_blocks.load(),
                    (unsigned long long)uma.dynamic_regions.load(),
                    (unsigned long long)uma.dynamic_verify.load(),
                    (unsigned long long)uma.watch_armed.load(),
                    (unsigned long long)uma.armed_regions.load(),
                    (unsigned long long)uma.watch_faults.load(),
                    (unsigned long long)uma.watch_notes.load(),
                    (unsigned long long)runtime.freeze_faults, (unsigned long long)runtime.io_waits,
                    runtime.promote_ns_total / 1e6, runtime.promote_ns_max / 1e6,
                    (unsigned long long)uma.direct_bindings.load(),
                    (unsigned long long)(uma.direct_bytes.load() >> 20),
                    (unsigned long long)uma.memo_hits.load(),
                    (unsigned long long)uma.memo_misses.load(),
                    (unsigned long long)uma.image_writes.load(),
                    (unsigned long long)uma.verify_checked.load(),
                    (unsigned long long)uma.verify_mismatches.load(),
                    (unsigned long long)shared_dma.count, double(shared_dma.bytes) / (1 << 20),
                    (unsigned long long)shared_dma.cpu, (unsigned long long)shared_dma.gpu,
                    (unsigned long long)demote.demotions,
                    (unsigned long long)(demote.demoted_bytes >> 20),
                    (unsigned long long)uma.demote_released.load(),
                    (unsigned long long)uma.demote_idle_dynamic.load(),
                    (unsigned long long)uma.demote_idle.load(),
                    (unsigned long long)(demote.kept_bytes >> 20),
                    (unsigned long long)uma.demote_retries.load(),
                    (unsigned long long)uma.demote_given_up.load(), demote.demote_ns_max / 1e6,
                    (unsigned long long)uma.repromotions.load(),
                    (unsigned long long)uma.refused_demoting.load());
        // bbport: DMA fills and copies into shared granules: where, the first 32 destinations, when
        // there are new ones since the last time.
        std::string dma_list;
        if (BbUma::SharedDmaNewList(dma_list)) {
            std::printf("UMA: DMA into shared granules, first destinations: %s\n", dma_list.c_str());
        }
        // Which class holds the VRAM copies, and whether the CPU had their pages (sharing saves
        // those) or not (GPU-only data: sharing saves nothing).
        std::string by_class;
        u64 total = 0;
        for (std::size_t c = 0; c < BbUma::ClassCount; ++c) {
            const u64 cpu = uma.arena_bytes[c][1].load(), gpu = uma.arena_bytes[c][0].load();
            total += cpu + gpu;
            if (cpu + gpu != 0) {
                by_class += fmt::format("{}{} {} MiB (CPU pages {}, GPU-only {})",
                                        by_class.empty() ? "" : ", ",
                                        BbUma::ClassName(static_cast<BbUma::Class>(c)),
                                        (cpu + gpu) >> 20, cpu >> 20, gpu >> 20);
            }
        }
        std::printf("Arena by class: %llu MiB: %s%s\n", (unsigned long long)(total >> 20),
                    by_class.empty() ? "nothing" : by_class.c_str(),
                    uma.arena_mincore_failures.load() ? " (mincore failed for some blocks)" : "");
        // Refusals of the classes allowed, by reason.
        static constexpr std::array<const char*, BbUma::Counters::RefusalKinds> reasons{
            "mapping", "cross-granule", "dynamic", "gpu-data", "image", "written", "promotion",
            "maps-cap", "demoting"};
        std::string refusals;
        for (std::size_t c = 0; c < BbUma::ClassCount; ++c) {
            std::string row;
            for (std::size_t k = 0; k < reasons.size(); ++k) {
                if (const u64 n = uma.refused_by[c][k].load()) {
                    row += fmt::format(" {} {}", reasons[k], n);
                }
            }
            if (!row.empty()) {
                refusals += fmt::format("{}{}:{}", refusals.empty() ? "" : "; ",
                                        BbUma::ClassName(static_cast<BbUma::Class>(c)), row);
            }
        }
        if (!refusals.empty()) {
            std::printf("UMA refusals by class: %s\n", refusals.c_str());
        }
    }
}

void VideoOutDriver::Flip(const Request& req) {
    // bbport: frame generation: the generated frame goes first and the real one half a flip
    // interval later (the average of the last flips, so frames come at an even rate).
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last_flip{};
    static double interval_ms = 33.3;
    const auto flip_time = Clock::now();
    if (last_flip != Clock::time_point{}) {
        const double ms = std::chrono::duration<double, std::milli>(flip_time - last_flip).count();
        if (ms > 0.0 && ms < 200.0) {
            interval_ms += (ms - interval_ms) * 0.2;
        }
    }
    last_flip = flip_time;
    const auto half = std::chrono::microseconds(s64(std::clamp(interval_ms, 8.0, 100.0) * 500.0));
    // Update HDR status before presenting, then present the frame (bbport: on the swap thread).
    RunPresenter([this, frame = req.frame, generated = req.generated, hdr = req.port->is_hdr,
                  half] {
        presenter->SetHDR(hdr);
        if (generated) {
            const auto shown = Clock::now();
            presenter->Present(generated);
            std::this_thread::sleep_until(shown + half);
        }
        presenter->Present(frame);
    });
    Vulkan::FrameCapture::OnFlip(req.index >= 0 ? req.port->buffer_slots[req.index].address_left
                                                : 0);
    BbStats::flips.fetch_add(1, std::memory_order_relaxed);

    // bbport: BB_FRAME_STATS=1 prints flip rate and frame time spread every 5 seconds.
    static const bool frame_stats = EmulatorSettingsImpl::Flag("BB_FRAME_STATS", false);
    if (frame_stats) {
        using Clock = std::chrono::steady_clock;
        static Clock::time_point window_start = Clock::now(), last = window_start;
        static u32 frames;
        static double worst_ms;
        const auto now = Clock::now();
        const double frame_ms = std::chrono::duration<double, std::milli>(now - last).count();
        worst_ms = std::max(worst_ms, frame_ms);
        static std::vector<double> intervals;
        intervals.push_back(frame_ms);
        last = now;
        // Stall diagnostics: what happened during a long frame.
        static u64 last_gpu_ns, last_images, last_image_bytes, last_buffer_bytes;
        static u64 last_t[6], last_minflt, last_sigf, last_pc, last_pp, last_rc, last_rp;
        const u64 pc = BbStats::protect_calls.load(), pp = BbStats::protect_pages.load(),
                  rc = BbStats::protect_revoke_calls.load(), rp = BbStats::protect_revoke_pages.load();
        const u64 minflt = BbStats::gpu_minor_faults.load(), sigf = BbStats::gpu_signal_faults.load();
        static u64 last_copy_cpu, last_copy_sys, last_copy_flt;
        const u64 copy_cpu = BbStats::t_copy_cpu.load(), copy_sys = BbStats::copy_sys_us.load(),
                  copy_flt = BbStats::copy_minflt.load();
        static u64 last_proc_flt, last_copy_ns, last_copy_bytes, last_rf, last_trf, last_twf;
        const u64 rf = BbStats::read_faults.load(), trf = BbStats::t_read_faults.load(),
                  twf = BbStats::t_write_faults.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       fault handlers: %llu read faults %.1f ms, write faults %.1f ms\n",
                        static_cast<unsigned long long>(rf - last_rf), (trf - last_trf) / 1e6,
                        (twf - last_twf) / 1e6);
        }
        last_rf = rf;
        last_trf = trf;
        last_twf = twf;
        const u64 copy_ns = BbStats::t_copy.load(), copy_bytes = BbStats::copy_bytes.load();
        u64 proc_flt = 0;
        if (rusage usage{}; getrusage(RUSAGE_SELF, &usage) == 0) {
            proc_flt = usage.ru_minflt;
        }
        const u64 t_now[6] = {BbStats::t_resident.load(), BbStats::t_protect.load(),
                              BbStats::t_image_create.load(), BbStats::t_refresh.load(),
                              BbStats::t_staging.load(), BbStats::t_host_wait.load()};
        static u64 last_draws, last_dispatches, last_subs, last_sys, last_user, last_invol, last_vol;
        const u64 draws = BbStats::draws.load(), dispatches = BbStats::dispatches.load(),
                  subs = BbStats::submissions.load(), sys_us = BbStats::gpu_sys_us.load(),
                  user_us = BbStats::gpu_user_us.load(), invol = BbStats::gpu_invol_switches.load(),
                  vol = BbStats::gpu_vol_switches.load();
        u64 gpu_ns = 0;
        if (const int clock = BbStats::gpu_thread_clock.load(); clock != -1) {
            timespec ts{};
            clock_gettime(static_cast<clockid_t>(clock), &ts);
            gpu_ns = u64(ts.tv_sec) * 1000000000ull + u64(ts.tv_nsec);
        }
        const u64 images = BbStats::images_registered.load();
        const u64 image_bytes = BbStats::image_upload_bytes.load();
        const u64 buffer_bytes = BbStats::buffer_upload_bytes.load();
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("Stall: %.1f ms frame; GPU thread on CPU %.1f ms; %llu images registered, "
                        "%.1f MB image uploads, %.1f MB buffer uploads\n",
                        frame_ms, (gpu_ns - last_gpu_ns) / 1e6,
                        static_cast<unsigned long long>(images - last_images),
                        (image_bytes - last_image_bytes) / 1e6,
                        (buffer_bytes - last_buffer_bytes) / 1e6);
            std::printf("       %llu draws, %llu dispatches, %llu submissions; GPU thread user %.1f ms, "
                        "kernel %.1f ms, %llu preempted, %llu waits\n",
                        static_cast<unsigned long long>(draws - last_draws),
                        static_cast<unsigned long long>(dispatches - last_dispatches),
                        static_cast<unsigned long long>(subs - last_subs), (user_us - last_user) / 1e3,
                        (sys_us - last_sys) / 1e3, static_cast<unsigned long long>(invol - last_invol),
                        static_cast<unsigned long long>(vol - last_vol));
        }
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       ms in: resident %.1f, protect %.1f, image create %.1f, "
                        "image refresh %.1f, staging %.1f, waiting for host copies %.1f\n",
                        (t_now[0] - last_t[0]) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                        (t_now[2] - last_t[2]) / 1e6, (t_now[3] - last_t[3]) / 1e6,
                        (t_now[4] - last_t[4]) / 1e6, (t_now[5] - last_t[5]) / 1e6);
        }
        static std::array<u64, 12> last_layer{};
        static u64 last_mprotects = 0, last_entries = 0;
        std::array<u64, 12> layer_now{};
        for (size_t i = 0; i < layer_now.size(); ++i) {
            layer_now[i] = BbStats::t_layer[i].load(std::memory_order_relaxed);
        }
        const u64 mprotects = BbStats::layer_mprotects.load(std::memory_order_relaxed);
        const u64 entries = BbStats::layer_entries_written.load(std::memory_order_relaxed);
        if (frame_ms > 40.0 && last_gpu_ns != 0 && layer_now != last_layer) {
            const auto ms = [&](size_t i) { return (layer_now[i] - last_layer[i]) / 1e6; };
            std::printf("       layer memory ms: traps set/cleared %.1f (%llu mprotect), "
                        "to VRAM %.1f, back in place %.1f, trap hits %.1f, yield %.1f, "
                        "volatile %.1f, republish %.1f (%llu entries: staging %.1f, guest view %.1f, "
                        "mirrors %.1f, copy %.1f), paged uploads %.1f\n",
                        ms(0), static_cast<unsigned long long>(mprotects - last_mprotects), ms(1),
                        ms(2), ms(3), ms(4), ms(5), ms(6),
                        static_cast<unsigned long long>(entries - last_entries), ms(8), ms(9),
                        ms(10), ms(11), ms(7));
        }
        last_layer = layer_now;
        last_mprotects = mprotects;
        last_entries = entries;
        if (frame_ms > 40.0 && last_gpu_ns != 0) {
            std::printf("       GPU thread page faults %llu (process %llu), protection faults %llu; "
                        "protect calls %llu (%llu pages), of which write-revoking %llu (%llu pages)\n",
                        static_cast<unsigned long long>(minflt - last_minflt),
                        static_cast<unsigned long long>(proc_flt - last_proc_flt),
                        static_cast<unsigned long long>(sigf - last_sigf),
                        static_cast<unsigned long long>(pc - last_pc),
                        static_cast<unsigned long long>(pp - last_pp),
                        static_cast<unsigned long long>(rc - last_rc),
                        static_cast<unsigned long long>(rp - last_rp));
        }
        last_pc = pc;
        last_pp = pp;
        last_rc = rc;
        last_rp = rp;
        last_minflt = minflt;
        if (frame_ms > 40.0 && last_gpu_ns != 0 && copy_ns > last_copy_ns) {
            std::printf("       guest copies %.1f MB in %.1f thread-ms, %.1f ms on CPU (kernel %.1f ms, "
                        "%llu page faults in large copies) (%.2f GB/s per thread)\n",
                        (copy_bytes - last_copy_bytes) / 1e6, (copy_ns - last_copy_ns) / 1e6,
                        (copy_cpu - last_copy_cpu) / 1e6, (copy_sys - last_copy_sys) / 1e3,
                        static_cast<unsigned long long>(copy_flt - last_copy_flt),
                        double(copy_bytes - last_copy_bytes) / double(copy_ns - last_copy_ns));
        }
        // bbport: BB_FRAME_LOG=path (with BB_FRAME_STATS): one line per flip, to find what the
        // long frames (stutter) have in common.
        static FILE* const frame_log = [] () -> FILE* {
            const char* path = std::getenv("BB_FRAME_LOG");
            FILE* file = path && *path ? std::fopen(path, "w") : nullptr;
            if (file) {
                std::fprintf(file, "t_s,frame_ms,present_wait_ms,tick_wait_ms,stage_a_cpu_ms,"
                                   "images,image_mb,buffer_mb,protect_ms,resident_ms,create_ms,"
                                   "refresh_ms,write_fault_ms,read_faults,guest_copy_mb,draws,"
                                   "dispatches,submissions,compiles,preupload_mb,kernel_ms,alloc_mb,"
                                   "free_mb\n");
            }
            return file;
        }();
        if (frame_log) {
            static const auto log_start = now;
            static u64 log_twf, log_tick, log_present, log_compiles, log_rf, log_preupload;
            static u64 log_alloc, log_free;
            const u64 tick = BbStats::tick_wait_ns.load(), present = BbStats::present_wait_ns.load();
            const u64 compiles_now = Vulkan::g_bb_compiles.load();
            // tick_wait_ns and the compile count are reset every stats window.
            const auto delta = [](u64 now_value, u64& last_value) {
                const u64 d = now_value >= last_value ? now_value - last_value : now_value;
                last_value = now_value;
                return d;
            };
            std::fprintf(frame_log,
                         "%.4f,%.2f,%.2f,%.2f,%.2f,%llu,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%llu,"
                         "%.2f,%llu,%llu,%llu,%llu,%.2f,%.2f,%.1f,%.1f\n",
                         std::chrono::duration<double>(now - log_start).count(), frame_ms,
                         delta(present, log_present) / 1e6, delta(tick, log_tick) / 1e6,
                         last_gpu_ns ? (gpu_ns - last_gpu_ns) / 1e6 : 0.0,
                         static_cast<unsigned long long>(images - last_images),
                         (image_bytes - last_image_bytes) / 1e6,
                         (buffer_bytes - last_buffer_bytes) / 1e6, (t_now[1] - last_t[1]) / 1e6,
                         (t_now[0] - last_t[0]) / 1e6, (t_now[2] - last_t[2]) / 1e6,
                         (t_now[3] - last_t[3]) / 1e6, delta(twf, log_twf) / 1e6,
                         static_cast<unsigned long long>(delta(rf, log_rf)),
                         (copy_bytes - last_copy_bytes) / 1e6,
                         static_cast<unsigned long long>(draws - last_draws),
                         static_cast<unsigned long long>(dispatches - last_dispatches),
                         static_cast<unsigned long long>(subs - last_subs),
                         static_cast<unsigned long long>(delta(compiles_now, log_compiles)),
                         delta(BbStats::preupload_bytes.load(), log_preupload) / 1e6,
                         last_gpu_ns ? (sys_us - last_sys) / 1e3 : 0.0,
                         delta(BbStats::device_alloc_bytes.load(), log_alloc) / 1e6,
                         delta(BbStats::device_free_bytes.load(), log_free) / 1e6);
            static u32 unflushed = 0;
            if (++unflushed >= 120) {
                std::fflush(frame_log);
                unflushed = 0;
            }
        }
        last_copy_ns = copy_ns;
        last_copy_cpu = copy_cpu;
        last_copy_sys = copy_sys;
        last_copy_flt = copy_flt;
        last_copy_bytes = copy_bytes;
        last_proc_flt = proc_flt;
        last_sigf = sigf;
        std::copy(std::begin(t_now), std::end(t_now), std::begin(last_t));
        last_draws = draws;
        last_dispatches = dispatches;
        last_subs = subs;
        last_sys = sys_us;
        last_user = user_us;
        last_invol = invol;
        last_vol = vol;
        last_gpu_ns = gpu_ns;
        last_images = images;
        last_image_bytes = image_bytes;
        last_buffer_bytes = buffer_bytes;
        ++frames;
        const double window = std::chrono::duration<double>(now - window_start).count();
        if (window >= 5.0) {
            const u32 compiles = Vulkan::g_bb_compiles.exchange(0);
            const u64 compile_ns = Vulkan::g_bb_compile_ns.exchange(0);
            const u64 direct = Vulkan::Scheduler::direct_recordings.exchange(0);
            const u64 faults = BbStats::tracker_faults.exchange(0);
            // GPU command thread CPU time per draw: comparable between builds even when the scene
            // (and so the frame rate) differs a little.
            static u64 window_draws = 0, window_gpu_us = 0;
            const u64 all_draws = BbStats::draws.load();
            const u64 gpu_us = BbStats::gpu_user_us.load() + BbStats::gpu_sys_us.load();
            const double us_per_draw = all_draws > window_draws
                                           ? double(gpu_us - window_gpu_us) / (all_draws - window_draws)
                                           : 0.0;
            const double draws_per_frame = frames ? double(all_draws - window_draws) / frames : 0.0;
            window_draws = all_draws;
            window_gpu_us = gpu_us;
            // Hot pages (RegionManager) and protection changes over this window.
            static u64 win_promoted, win_expired, win_refused, win_protect, win_revoke;
            static u32 win_epoch;
            const u64 promoted = BbStats::hot_promoted.load(), expired = BbStats::hot_expired.load(),
                      refused = BbStats::hot_refused.load(), protects = BbStats::protect_calls.load(),
                      revokes = BbStats::protect_revoke_calls.load();
            const u64 d_promoted = promoted - win_promoted, d_expired = expired - win_expired,
                      d_refused = refused - win_refused, d_protects = protects - win_protect,
                      d_revokes = revokes - win_revoke;
            win_promoted = promoted;
            win_expired = expired;
            win_refused = refused;
            win_protect = protects;
            win_revoke = revokes;
            const u32 epoch = BbStats::hot_epoch.load(), d_epochs = epoch - win_epoch; // u32 wraps
            win_epoch = epoch;
            const long long hot_pages = BbStats::hot_pages.load();
            {
                // bbport: what became of the window faults (RegionManager::NoteWindowFault).
                const u64 noted = BbStats::hot_window_faults.exchange(0),
                          short_streak = BbStats::hot_short.exchange(0),
                          empty = BbStats::hot_empty.exchange(0);
                std::printf("Hot pages: %.0f/s window faults noted (first of a frame), %.0f/s with a "
                            "streak still short, %.0f/s with nothing to add (GPU-modified or hot), "
                            "%llu promoted, %llu refused in this window\n",
                            noted / window, short_streak / window, empty / window,
                            (unsigned long long)d_promoted, (unsigned long long)d_refused);
            }
            std::printf("Frame stats: %.1f FPS, worst frame %.1f ms (vblank %u Hz); "
                        "%u shader/pipeline compiles, %.1f ms; %llu recorder syncs; "
                        "%.0f write faults/s, %lld hot pages (%.1f MiB; +%llu/-%llu windows, %llu "
                        "refused), %.0f protect calls/s (%.0f revoking), %.0f hot epochs/s; GPU thread %.2f us/draw, "
                        "%.0f draws/frame, idle %.1f%%; blocked: recorder %.1f%%, host copies "
                        "%.1f%% (%.0f/frame, %.0f/frame not needed), copy threads %.1f%%, GPU ticks %.1f%%; "
                        "reduced-size draws %.0f/frame of %.0f in the scene\n",
                        frames / window, worst_ms, EmulatorSettings.GetVblankFrequency(), compiles,
                        compile_ns / 1e6, static_cast<unsigned long long>(direct),
                        faults / window, hot_pages, hot_pages * 4096.0 / (1024.0 * 1024.0),
                        static_cast<unsigned long long>(d_promoted),
                        static_cast<unsigned long long>(d_expired),
                        static_cast<unsigned long long>(d_refused), d_protects / window,
                        d_revokes / window, d_epochs / window, us_per_draw, draws_per_frame,
                        BbStats::gpu_idle_ns.exchange(0) / (window * 1e7),
                        BbStats::sync_recording_ns.exchange(0) / (window * 1e7),
                        BbStats::host_copies_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(BbStats::host_copy_waits.exchange(0)) / frames : 0.0,
                        frames ? double(BbStats::host_copy_waits_skipped.exchange(0)) / frames : 0.0,
                        BbStats::copy_threads_wait_ns.exchange(0) / (window * 1e7),
                        BbStats::tick_wait_ns.exchange(0) / (window * 1e7),
                        frames ? double(BbStats::reduced_draws.exchange(0)) / frames : 0.0,
                        frames ? double(BbStats::scene_draws.exchange(0)) / frames : 0.0);
            VideoCore::PageManager::ReportFaultSites();
            if (const u64 notes = BbStats::cpu_write_notes.exchange(0)) {
                std::printf("Write notices: %.0f/s, %.2f MB/s (libc copies over pages the GPU side "
                            "watches)\n",
                            notes / window, BbStats::cpu_write_note_bytes.exchange(0) / (window * 1e6));
            }
            {
                const u64 ranges = BbFault::prepare_ranges.exchange(0),
                          pages = BbFault::prepare_pages.exchange(0),
                          done = BbFault::drains_done.exchange(0),
                          skipped = BbFault::drains_skipped.exchange(0),
                          waits = BbFault::lock_waits.exchange(0),
                          fault_waits = BbFault::fault_lock_waits.exchange(0),
                          sleeps = BbFault::lock_sleeps.exchange(0);
                const double prepare_ms = BbFault::prepare_ns.exchange(0) / 1e6,
                             wait_ms = BbFault::lock_wait_ns.exchange(0) / 1e6,
                             fault_wait_ms = BbFault::fault_lock_wait_ns.exchange(0) / 1e6;
                if (ranges || done || skipped || waits) {
                    std::printf("Write fault tracking: %.0f/s ranges announced before HLE writes "
                                "(%.0f pages/s = faults avoided, %.1f ms/s); GPU thread write faults "
                                "drained the draw pipe %.0f/s, skipped %.0f/s; lock waits %.0f/s "
                                "(%.1f ms/s, %.0f/s asleep), on the fault path %.0f/s (%.1f ms/s)\n",
                                ranges / window, pages / window, prepare_ms / window, done / window,
                                skipped / window, waits / window, wait_ms / window, sleeps / window,
                                fault_waits / window, fault_wait_ms / window);
                }
            }
            {
                // bbport: the fault path's waits by lock, and the texture cache skips.
                double ms[BbFault::KindCount];
                u64 n[BbFault::KindCount];
                u64 total = 0;
                for (unsigned k = 0; k < BbFault::KindCount; ++k) {
                    n[k] = BbFault::kind_waits[k].exchange(0);
                    ms[k] = BbFault::kind_wait_ns[k].exchange(0) / 1e6;
                    total += n[k];
                }
                const u64 checks = BbFault::texture_checks.exchange(0),
                          skips = BbFault::texture_skips.exchange(0);
                if (total || checks) {
                    std::printf("Fault path waits by lock: page manager %.0f/s (%.1f ms/s), buffer "
                                "regions %.0f/s (%.1f ms/s), texture cache %.0f/s (%.1f ms/s), "
                                "other %.0f/s (%.1f ms/s); texture cache skipped on %.0f/s of "
                                "%.0f/s fault invalidations (BB_FAULT_SKIP_TEXTURES)\n",
                                n[BbFault::KindPageManager] / window,
                                ms[BbFault::KindPageManager] / window,
                                n[BbFault::KindBufferRegion] / window,
                                ms[BbFault::KindBufferRegion] / window,
                                n[BbFault::KindTextureCache] / window,
                                ms[BbFault::KindTextureCache] / window,
                                n[BbFault::KindOther] / window, ms[BbFault::KindOther] / window,
                                skips / window, checks / window);
                }
            }
            if (BbFault::hold_stats) {
                // bbport: how long the buffer cache's region locks were held, and by whom.
                double ms[2], max_ms[2];
                u64 n[2], over[2];
                for (int r = 0; r < 2; ++r) {
                    n[r] = BbFault::hold_count[r].exchange(0);
                    ms[r] = BbFault::hold_ns[r].exchange(0) / 1e6;
                    over[r] = BbFault::hold_long[r].exchange(0);
                    max_ms[r] = BbFault::hold_max_ns[r].exchange(0) / 1e6;
                }
                if (n[0] || n[1]) {
                    std::printf("Buffer region lock holds: GPU side %.0f/s (%.1f ms/s, %.0f/s over "
                                "1 ms, longest %.1f ms); fault path %.0f/s (%.1f ms/s, %.0f/s over "
                                "1 ms, longest %.1f ms) (BB_LOCK_HOLD_STATS)\n",
                                n[0] / window, ms[0] / window, over[0] / window, max_ms[0],
                                n[1] / window, ms[1] / window, over[1] / window, max_ms[1]);
                }
            }
            Vulkan::Breadcrumbs::PrintProgress();
            PrintMemory();
            PrintMemorySplit();
            if (const u64 in_place = BbStats::bound_in_place_bytes.exchange(0)) {
                std::printf("Buffer bindings: %.1f MB/frame in place (%.1f GPU-written), %.1f MB/frame "
                            "VRAM copies\n",
                            in_place / (frames * 1e6),
                            BbStats::bound_in_place_written_bytes.exchange(0) / (frames * 1e6),
                            BbStats::bound_vram_bytes.exchange(0) / (frames * 1e6));
            }
            {
                const u64 updates = BbStats::gpu_data_updates.exchange(0);
                const u64 copied_back = BbStats::copied_back_blocks.exchange(0);
                const u64 readbacks = BbStats::readbacks.exchange(0);
                const u64 late = BbStats::late_vram_writes.exchange(0);
                if (updates + copied_back + readbacks + late != 0) {
                    std::printf("GPU data in VRAM: %.1f command writes/s put into it, %.1f exact writes/s "
                                "(labels, CPU bytes beside GPU data), %.1f blocks/s copied back, "
                                "%.1f readbacks/s\n",
                                updates / window, late / window, copied_back / window,
                                readbacks / window);
                }
            }
            Libraries::Kernel::ReportEqueueWaits(frames);
            if (static int heap_reports = 0; ++heap_reports % 6 == 1) {
                BbHeapSites::Report();
            }
            runtime_wait_report(frames);
            for (std::size_t i = 0; i < BbStats::range_allocators.size(); ++i) {
                if (const u64 a = BbStats::range_allocators[i].load()) {
                    std::printf("%s %#llx: %llu live, %.1f MB", i ? ";" : "GPU range allocators:",
                                (unsigned long long)a, (unsigned long long)BbStats::range_live[i].load(),
                                BbStats::range_bytes[i].load() / 1e6);
                }
            }
            if (BbStats::range_allocators[0].load()) {
                std::printf("\n");
            }
            std::printf("Gnm: %.1f sceGnmSubmitDone/frame, %.1f sceGnmAreSubmitsAllowed/frame, %.1f refused/frame; "
                        "guest waited for the previous frame %.1fx %.2f ms/frame; %.1f compute queue submissions/frame\n",
                        BbStats::submit_done_calls.exchange(0) / double(frames),
                        BbStats::submits_allowed_queries.exchange(0) / double(frames),
                        BbStats::submits_refused.exchange(0) / double(frames),
                        BbStats::gnm_frame_waits.exchange(0) / double(frames),
                        BbStats::gnm_frame_wait_ns.exchange(0) / (1e6 * double(frames)),
                        BbStats::asc_submits.exchange(0) / double(frames));
            std::printf("EOP fences: %llu decoded, %llu labels written, %lld pending; %.1f labels/frame "
                        "written by the GPU\n",
                        (unsigned long long)BbStats::eop_decoded.load(),
                        (unsigned long long)BbStats::eop_written.load(),
                        (long long)(BbStats::eop_decoded.load() - BbStats::eop_written.load()),
                        BbStats::gpu_labels.exchange(0) / double(frames));
            if (const u64 early = BbStats::idle_flushes.exchange(0)) {
                std::printf("Honest labels: %.1f submissions/frame sent early (GPU idle)\n",
                            early / double(frames));
            }
            {
                uint64_t sleeps = 0, sleep_ns = 0;
                runtime_sleep_stats(&sleeps, &sleep_ns);
                if (sleeps != 0 && frames != 0) {
                    std::printf("Guest sleeps per frame: %.1f, %.2f ms\n", sleeps / double(frames),
                                sleep_ns / (frames * 1e6));
                }
            }
            if (const u64 copies = BbStats::shadow_copies.exchange(0)) {
                std::printf("Shadow copies: %.0f/frame, %.1f MB/frame (in-place data the CPU writes, "
                            "copied into VRAM for reading)\n",
                            copies / double(frames), BbStats::shadow_bytes.exchange(0) / (frames * 1e6));
            }
            if (const u64 allocs = BbStats::gpu_range_allocs.exchange(0)) {
                std::printf("Guest GPU memory: %.0f ranges/s handed out, %.2f MB/s\n", allocs / window,
                            BbStats::gpu_range_alloc_bytes.exchange(0) / (window * 1e6));
            }
            // bbport: parallel Vulkan recording (vk_scheduler.h): command buffer segments.
            if (const u64 submits = Vulkan::Scheduler::recorded_submissions.exchange(0)) {
                const u64 segments = Vulkan::Scheduler::recorded_segments.exchange(0);
                std::printf("Recording: %.1f submissions/frame, %.2f command buffers each\n",
                            frames ? double(submits) / frames : 0.0, double(segments) / submits);
            }
            BbWaitTrace::Report(window);
            // Frame pacing: spread of the guest flip intervals (judder that the mean hides).
            if (intervals.size() > 2) {
                std::vector<double> sorted = intervals;
                std::sort(sorted.begin(), sorted.end());
                const double median = sorted[sorted.size() / 2];
                double sum = 0, sq = 0;
                u32 spikes = 0;
                for (const double ms : intervals) {
                    sum += ms;
                    sq += ms * ms;
                    spikes += ms > 1.5 * median;
                }
                const double mean = sum / intervals.size();
                std::printf("Frame pacing: median %.2f ms, stddev %.2f ms, p99 %.2f ms, "
                            "%u frames over 1.5x median\n",
                            median, std::sqrt(std::max(0.0, sq / intervals.size() - mean * mean)),
                            sorted[std::min(sorted.size() - 1, sorted.size() * 99 / 100)], spikes);
            }
            intervals.clear();
            window_start = now;
            frames = 0;
            worst_ms = 0;
        }
    }

    // bbport BB_HONEST_FLIPS=1 (experiment): the flip completes once the GPU has finished the
    // frame, as on the PS4, where the display flips at a vblank after the end of the frame's
    // commands, instead of when the frame is queued. It did not change how often the game drew
    // every light with FSR on (2 of 4 route runs), so it stays off.
    static const bool honest_flips = [] {
        const char* env = std::getenv("BB_HONEST_FLIPS");
        return env && env[0] == '1';
    }();
    if (honest_flips) {
        presenter->WaitRendered(req.frame);
    }

    // Update flip status.
    auto* port = req.port;
    {
        std::unique_lock lock{port->port_mutex};
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
        flip_status.tsc = Libraries::Kernel::sceKernelReadTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
    }

    // Trigger flip events for the port.
    for (auto event : port->flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                static_cast<u64>(OrbisVideoOutInternalEventId::Flip),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // bbport: this flip is processed, no longer in flight.
    if (req.index != -1) {
        port->flips_in_flight[req.index].fetch_sub(1);
    }

    // Reset prev flip label
    // bbport: only if no newer flip of that buffer is in flight: its GPU label write (=1) may
    // already have happened and the flip IRQ still has to see it.
    if (port->prev_index != -1 && port->flips_in_flight[port->prev_index].load() == 0) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;
}

void VideoOutDriver::DrawBlankFrame() {
    RunPresenter([this] {
        const auto empty_frame = presenter->PrepareBlankFrame(true);
        presenter->Present(empty_frame, false, false);
    }, true);
}

void VideoOutDriver::DrawLastFrame() {
    RunPresenter([this] {
        const auto frame = presenter->PrepareLastFrame();
        if (frame != nullptr) {
            presenter->Present(frame, true);
        }
    }, true);
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        } else if (index != -1) {
            // bbport: EOP flips were counted in sceVideoOutSubmitEopFlip.
            port->flips_in_flight[index].fetch_add(1);
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Libraries::Kernel::sceKernelReadTsc();
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    // bbport: a frame is submitted: its CPU work duration goes to the performance hint session.
    BbAdpf::FrameSubmitted();
    const u64 latency_id = index == -1 ? 0 : Vulkan::FrameLatency::Begin(); // BB_LSFG_LATENCY
    Vulkan::Frame* frame;
    if (index == -1) {
        frame = presenter->PrepareBlankFrame(false);
    } else {
        const auto& buffer = port->buffer_slots[index];
        ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
        const auto& group = port->groups[buffer.group_index];
        frame = presenter->PrepareFrame(group, buffer.address_left);
        frame->latency_id = latency_id;
    }
    Vulkan::Frame* const generated = presenter->TakeGeneratedFrame();

    {
        std::scoped_lock lock{mutex};
        requests.push({
            .frame = frame,
            .generated = generated,
            .port = port,
            .flip_arg = flip_arg,
            .index = index,
            .eop = is_eop,
        });
    }
    request_cv.notify_one();
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    const std::chrono::nanoseconds vblank_period(1000000000 /
                                                 EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    // bbport: frame limit (see EmulatorSettings::GetFrameLimit). A request waits in the queue
    // until its slot; a late flip moves the slots (BB_PACE_CATCHUP=1: they advance by one
    // period and may lag one behind, so a late frame was followed by an early one: a saw in the
    // frame time at 30 FPS).
    static const bool catch_up = [] {
        const char* env = std::getenv("BB_PACE_CATCHUP");
        return env && env[0] == '1';
    }();
    u32 frame_limit = EmulatorSettings.GetFrameLimit();
    std::chrono::nanoseconds frame_period{frame_limit ? 1000000000 / frame_limit : 0};
    auto next_flip = std::chrono::steady_clock::now();
    const auto next_slot = [&](std::chrono::steady_clock::time_point slot,
                               std::chrono::steady_clock::time_point at) {
        return catch_up ? std::max(slot + frame_period, at - frame_period)
                        : std::max(slot, at) + frame_period;
    };
    std::printf("VideoOut: vblank %u Hz, frame limit %u FPS\n",
                EmulatorSettings.GetVblankFrequency(), frame_limit);

    const auto receive_request = [this] -> Request {
        std::scoped_lock lk{mutex};
        if (!requests.empty()) {
            const auto request = requests.front();
            requests.pop();
            return request;
        }
        return {};
    };

    // bbport: with a frame limit or the uncapped presets a queued flip is presented as soon as
    // it arrives and its slot allows (no limit: at once), between vblanks, instead of on the
    // next vblank tick.
    const bool immediate_flips = frame_limit != 0 || EmulatorSettings.IsUncappedVblank();

    // Generated frames waiting for their time on screen: the swap thread's, when there is one.
    const auto hand_over_due = [this] {
        return separate_swap ? std::chrono::steady_clock::time_point::max() : presenter->HandOverDue();
    };

    while (!token.stop_requested()) {
        timer.Start();
        if (!separate_swap) {
            presenter->HandOver();
        }
        BbLive::Poll();
        if (const u32 limit = EmulatorSettings.GetFrameLimit(); limit != frame_limit) {
            frame_limit = limit;
            frame_period = std::chrono::nanoseconds(limit ? 1000000000 / limit : 0);
            next_flip = std::chrono::steady_clock::now();
            std::printf("VideoOut: frame limit %u FPS\n", limit);
        }
        const auto tick_deadline = std::chrono::steady_clock::now() + vblank_period;

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        // Check if it's time to take a request.
        auto& vblank_status = main_port.vblank_status;
        const auto now = std::chrono::steady_clock::now();
        const bool flip_slot = !frame_limit || now >= next_flip;
        if (flip_slot && vblank_status.count % (main_port.flip_rate + 1) == 0) {
            const auto request = receive_request();
            if (request && frame_limit) {
                next_flip = next_slot(next_flip, now);
            }
            if (!request) {
                if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
                    if (!main_port.is_open) {
                        DrawBlankFrame();
                    } else if (ImGui::Core::MustKeepDrawing()) {
                        DrawLastFrame();
                    }
                }
            } else {
                Flip(request);
                FRAME_END;
            }
        }

        {
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{main_port.vo_mutex};

            // Trigger flip events for the port
            for (auto event : main_port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        static_cast<u64>(OrbisVideoOutInternalEventId::Vblank),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (vblank_status.count << 16)));
                }
            }

            // Update vblank status
            vblank_status.count++;
            vblank_status.process_time = Libraries::Kernel::sceKernelGetProcessTime();
            vblank_status.tsc = Libraries::Kernel::sceKernelReadTsc();
            main_port.vblank_cv.notify_all();
        }

        if (!immediate_flips || main_port.flip_rate != 0) {
            timer.End();
            continue;
        }
        while (!token.stop_requested()) {
            {
                std::unique_lock lk{mutex};
                const auto due = hand_over_due();
                if (!request_cv.wait_until(lk, std::min(tick_deadline, due),
                                           [&] { return !requests.empty(); })) {
                    if (due >= tick_deadline) {
                        break; // next vblank
                    }
                    lk.unlock();
                    presenter->HandOver();
                    continue;
                }
            }
            if (std::chrono::steady_clock::now() < next_flip) {
                if (next_flip >= tick_deadline) {
                    break;
                }
                std::this_thread::sleep_until(next_flip);
            }
            const auto now = std::chrono::steady_clock::now();
            const auto request = receive_request();
            if (request) {
                next_flip = next_slot(next_flip, now);
                Flip(request);
                FRAME_END;
            }
        }
        if (const auto due = hand_over_due(); due < tick_deadline) {
            std::this_thread::sleep_until(due);
            presenter->HandOver();
        }
        std::this_thread::sleep_until(tick_deadline);
    }
}

} // namespace Libraries::VideoOut
