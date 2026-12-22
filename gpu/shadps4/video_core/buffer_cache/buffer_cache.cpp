// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>
#include <array>
#include <map>
#include <unordered_map>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <magic_enum/magic_enum.hpp>
#include "bbport_copy.h"
#include "bbport_toggles.h"
#include "bbport_sections.h"
#include "bbport_free_check.h"
#include "bbport_guest_memory.h"
#include "bbport_uma.h"
#include "bbport_tex_home.h"
#include "game_profile.h"
#include "bblayer_gpu_memory.h"
#include "bblayer_write_traps.h"
#include "common/alignment.h"
#include "core/emulator_settings.h"
#include "core/memory.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/buffer_cache/vram_pressure.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/buffer_cache/memory_tracker.h"
#include "video_core/buffer_cache/page_generation.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/texture_cache/texture_cache.h"

#include <mutex>
#include <pthread.h>
#include "bbport_cpu.h"
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <fmt/format.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cerrno>
#include <ucontext.h>
#include "common/signal_context.h"
#include "core/signals.h"
#include <vk_mem_alloc.h>

extern "C" int runtime_memory_vma_info(uintptr_t address, int* prot, int* type, uintptr_t* end);
extern "C" int runtime_memory_direct_phys(uintptr_t address, uint64_t* phys, uintptr_t* end);
/// bbport BB_UMA: whether the granule holding direct memory `phys` is shared with the GPU.
extern "C" int runtime_memory_granule_shared(uint64_t phys);
/// The runtime's mapping table generation (odd while it changes).
extern "C" const uint64_t* runtime_memory_generation(void);

/// The layer's memory module asks the runtime where direct memory is mapped.
static bool LayerTranslate(uint64_t va, uint64_t* phys, uint64_t* end) {
    uintptr_t map_end = 0;
    if (!runtime_memory_direct_phys(va, phys, &map_end)) {
        return false;
    }
    *end = map_end;
    return true;
}

namespace VideoCore {

namespace {
// bbport: the tick of the newest GPU write per 64 KiB of guest memory, per 1 MiB for writes over
// 16 MiB (ObtainBuffer with is_written: the only place ranges become GPU-modified). A readback
// waits for that submission only and copies on the readback queue, not behind the queued
// frames; a coarser grain let a buffer the GPU writes every frame hold up its neighbours.
// Read for every small constant binding of every draw (the GPU command thread, thousands of times
// a frame) while the draw recording thread notes writes: lock-free sparse page tables (a mutex and
// hash maps here took a third of that thread). Guest addresses below 2^40.
struct GpuWriteTicks {
    static constexpr u64 FineShift = 16, CoarseShift = 20;
    static constexpr u64 FineLimit = 16_MB;
    static constexpr u64 AddressBits = 40, LeafBits = 12, LeafMask = (1ull << LeafBits) - 1;
    struct Table {
        explicit Table(u64 shift_)
            : shift{shift_}, leaves((1ull << (AddressBits - shift_)) >> LeafBits) {}
        u64 shift;
        /// Page -> tick of the newest write; a leaf of 4096 pages is made at its first write.
        std::vector<std::atomic<std::atomic<u64>*>> leaves;
        std::atomic<u64>* Leaf(u64 page) const {
            return leaves[page >> LeafBits].load(std::memory_order_acquire);
        }
    };
    Table fine{FineShift};   ///< 64 KiB pages
    Table coarse{CoarseShift}; ///< 1 MiB pages (writes over FineLimit)
    std::mutex mutex;          ///< leaf creation
    void Note(u64 address, u64 size, u64 tick) {
        if (size == 0 || (address + size - 1) >> AddressBits) {
            return;
        }
        auto& table = size <= FineLimit ? fine : coarse;
        for (u64 page = address >> table.shift; page <= (address + size - 1) >> table.shift;
             ++page) {
            std::atomic<u64>* leaf = table.Leaf(page);
            if (!leaf) {
                std::scoped_lock lk{mutex};
                leaf = table.Leaf(page);
                if (!leaf) {
                    leaf = new std::atomic<u64>[1ull << LeafBits]{};
                    table.leaves[page >> LeafBits].store(leaf, std::memory_order_release);
                }
            }
            leaf[page & LeafMask].store(tick, std::memory_order_release);
        }
    }
    /// The newest write tick in the range, 0 when none is known.
    u64 Newest(u64 address, u64 size) const {
        if (size == 0 || (address + size - 1) >> AddressBits) {
            return 0;
        }
        u64 newest = 0;
        for (const Table* table : {&fine, &coarse}) {
            const u64 last = (address + size - 1) >> table->shift;
            for (u64 page = address >> table->shift; page <= last; ++page) {
                if (const std::atomic<u64>* leaf = table->Leaf(page)) {
                    newest = std::max(newest, leaf[page & LeafMask].load(std::memory_order_acquire));
                } else {
                    page |= LeafMask; // nothing written in this leaf
                }
            }
        }
        return newest;
    }
};
GpuWriteTicks& WriteTicks() {
    static GpuWriteTicks write_ticks;
    return write_ticks;
}

// bbport (BB_READBACK_LOG): the newest GPU-written bindings, to show which writes a readback that
// waited for the GPU overlapped (a binding wider than what the shader writes would show here).
struct WrittenBinding {
    u64 address, size, tick;
};
std::array<WrittenBinding, 4096> written_bindings;
std::atomic<u64> written_head{0};

// bbport: BB_READBACK_LOG=path — every download of GPU-written buffer memory back to guest
// memory (a CPU write to a range the GPU wrote): who asked, where, how much, how long it took,
// how old the GPU's newest write there was, and whether the readback queue served it.
struct ReadbackLog {
    FILE* file = nullptr;
    std::mutex mutex;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};
ReadbackLog* Readbacks() {
    static ReadbackLog* const log = [] () -> ReadbackLog* {
        const char* path = std::getenv("BB_READBACK_LOG");
        if (!path || !*path) {
            return nullptr;
        }
        auto* readbacks = new ReadbackLog;
        readbacks->file = std::fopen(path, "w");
        if (!readbacks->file) {
            delete readbacks;
            return nullptr;
        }
        std::fprintf(readbacks->file, "t_s,requester,address,window_kb,downloaded_kb,copies,is_write,"
                                      "wait_ms,ticks_since_write,write_done,readback_queue\n");
        return readbacks;
    }();
    return log;
}
thread_local const char* readback_requester = "";
thread_local bool readback_is_write = false;

/// bbport: copies finished GPU data out of an arena on the readback queue (Instance), waiting
/// only for those writes (the timeline semaphore at their tick), not for the queued frames.
class FastReadback {
public:
    explicit FastReadback(const Vulkan::Instance& instance)
        : device{instance.GetDevice()}, queue{instance.GetReadbackQueue()},
          allocator{instance.GetAllocator()} {
        if (!queue) {
            return;
        }
        pool = Vulkan::Check(device.createCommandPoolUnique({
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetReadbackQueueFamilyIndex(),
        }));
        cmdbuf = Vulkan::Check(device.allocateCommandBuffers({
            .commandPool = *pool,
            .level = vk::CommandBufferLevel::ePrimary,
            .commandBufferCount = 1,
        }))[0];
        fence = Vulkan::Check(device.createFenceUnique({}));
    }
    ~FastReadback() {
        if (buffer) {
            vmaDestroyBuffer(allocator, buffer, allocation);
        }
    }

    [[nodiscard]] bool Available() const noexcept {
        return bool(queue);
    }

    /// Copies `copies` (destination offsets from 0) of `arena` once `semaphore` reaches `tick`;
    /// returns the host copy, or null on failure (the caller takes the regular path).
    const u8* Copy(const Buffer* arena, std::span<const vk::BufferCopy> copies, u64 total,
                   vk::Semaphore semaphore, u64 tick) {
        if (!Ensure(total)) {
            return nullptr;
        }
        Vulkan::Check(cmdbuf.reset());
        Vulkan::Check(cmdbuf.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit}));
        cmdbuf.copyBuffer(arena->Handle(), vk::Buffer{buffer}, copies);
        const vk::MemoryBarrier2 to_host{
            .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
            .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask = vk::PipelineStageFlagBits2::eHost,
            .dstAccessMask = vk::AccessFlagBits2::eHostRead,
        };
        cmdbuf.pipelineBarrier2({.memoryBarrierCount = 1, .pMemoryBarriers = &to_host});
        Vulkan::Check(cmdbuf.end());
        const vk::SemaphoreSubmitInfo wait{
            .semaphore = semaphore,
            .value = tick,
            .stageMask = vk::PipelineStageFlagBits2::eTransfer,
        };
        const vk::CommandBufferSubmitInfo command{.commandBuffer = cmdbuf};
        const vk::SubmitInfo2 submit{
            .waitSemaphoreInfoCount = 1,
            .pWaitSemaphoreInfos = &wait,
            .commandBufferInfoCount = 1,
            .pCommandBufferInfos = &command,
        };
        if (queue.submit2(submit, *fence) != vk::Result::eSuccess) {
            return nullptr;
        }
        const auto result = device.waitForFences(*fence, vk::True, UINT64_MAX);
        Vulkan::Check(device.resetFences(*fence));
        if (result != vk::Result::eSuccess) {
            return nullptr;
        }
        vmaInvalidateAllocation(allocator, allocation, 0, VK_WHOLE_SIZE);
        return mapped;
    }

private:
    bool Ensure(u64 size) {
        if (size <= capacity) {
            return true;
        }
        if (buffer) {
            vmaDestroyBuffer(allocator, buffer, allocation);
            buffer = VK_NULL_HANDLE;
            capacity = 0;
        }
        const u64 new_capacity = std::max<u64>(std::bit_ceil(size), 1_MB);
        const VkBufferCreateInfo buffer_ci{
            .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
            .size = new_capacity,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        };
        const VmaAllocationCreateInfo alloc_ci{
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT |
                     VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
        };
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(allocator, &buffer_ci, &alloc_ci, &buffer, &allocation, &info) !=
            VK_SUCCESS) {
            buffer = VK_NULL_HANDLE;
            return false;
        }
        mapped = static_cast<u8*>(info.pMappedData);
        capacity = new_capacity;
        return true;
    }

    vk::Device device;
    vk::Queue queue;
    VmaAllocator allocator;
    vk::UniqueCommandPool pool;
    vk::CommandBuffer cmdbuf;
    vk::UniqueFence fence;
    VkBuffer buffer = VK_NULL_HANDLE;
    VmaAllocation allocation = nullptr;
    u8* mapped = nullptr;
    u64 capacity = 0;
};
std::mutex fast_readback_mutex;
/// One readback queue user for the old model's downloads and the module's read traps.
FastReadback& SharedReadback(const Vulkan::Instance& instance) {
    static FastReadback readback{instance};
    return readback;
}

// bbport: BB_GPU_WRITE_TWINS=1 — a guest write into a page that holds bytes the GPU is still
// writing (counters, small compute outputs rewritten every frame) does not wait for the GPU: the
// guest's copy of those bytes is kept as a "twin" and the page becomes CPU-modified at once.
// Uploads leave the GPU's bytes in the arena while the guest bytes still match their twin (the
// guest did not write them); downloads do not overwrite guest bytes that no longer match it (the
// guest wrote them since). Only pages with at most BB_GPU_WRITE_TWINS_MAX (1024) GPU-written
// bytes: larger outputs (vertices the CPU reads back, FaceGen) keep waiting for the GPU.
// Not with BB_READBACKS=2: a twinned page stays GPU-modified (read-protected) while the guest may
// write it, a write-only page the page manager cannot make (it stopped at the first cutscene).
bool TwinsEnabled() {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_GPU_WRITE_TWINS");
        return env && env[0] == '1' &&
               EmulatorSettings.GetReadbacksMode() != GpuReadbacksMode::Precise;
    }();
    return enabled;
}
u64 TwinsMaxBytes() {
    static const u64 max_bytes = [] {
        const char* env = std::getenv("BB_GPU_WRITE_TWINS_MAX");
        return env ? std::strtoull(env, nullptr, 10) : 1024ull;
    }();
    return max_bytes;
}
std::mutex twins_mutex;
std::map<VAddr, std::vector<u8>> twins; ///< start -> guest bytes when the twin was made
std::atomic<u64> twin_faults{0}, twin_kept_bytes{0}, twin_guest_bytes{0};

enum class TwinRun { None, Unchanged, Changed };

/// Calls func(start, end, TwinRun) over [begin, end) in order (twins_mutex held).
template <typename Func>
void ForEachTwinRun(VAddr begin, VAddr end, Func&& func) {
    VAddr cursor = begin;
    auto it = twins.upper_bound(begin);
    if (it != twins.begin()) {
        --it;
    }
    for (; it != twins.end() && it->first < end; ++it) {
        const VAddr start = it->first, stop = it->first + it->second.size();
        if (stop <= begin) {
            continue;
        }
        const VAddr from = std::max(start, begin), to = std::min(stop, end);
        if (cursor < from) {
            func(cursor, from, TwinRun::None);
        }
        // bbport: through the backing view: with BB_READBACKS=2 the page is read-protected, and a
        // fault here (GPU thread, twins_mutex held) waited for a readback needing twins_mutex:
        // the game froze at the first cutscene (a movie frame written into GPU-written memory).
        thread_local std::vector<u8> guest_bytes;
        guest_bytes.resize(to - from);
        Core::Memory::Instance()->ReadBacking(from, guest_bytes.data(), to - from);
        const u8* guest = guest_bytes.data();
        const u8* twin = it->second.data() + (from - start);
        VAddr run = from;
        bool same = guest[0] == twin[0];
        for (VAddr at = from + 1; at <= to; ++at) {
            const bool now_same = at < to && guest[at - from] == twin[at - from];
            if (at == to || now_same != same) {
                func(run, at, same ? TwinRun::Unchanged : TwinRun::Changed);
                run = at;
                same = now_same;
            }
        }
        cursor = to;
    }
    if (cursor < end) {
        func(cursor, end, TwinRun::None);
    }
}

/// Drops the twins' parts in [begin, end), keeping the parts outside it (twins_mutex held).
void EraseTwins(VAddr begin, VAddr end) {
    auto it = twins.upper_bound(begin);
    if (it != twins.begin()) {
        --it;
    }
    while (it != twins.end() && it->first < end) {
        const VAddr start = it->first, stop = it->first + it->second.size();
        if (stop <= begin) {
            ++it;
            continue;
        }
        std::vector<u8> bytes = std::move(it->second);
        it = twins.erase(it);
        if (start < begin) {
            twins[start] = std::vector<u8>(bytes.begin(), bytes.begin() + (begin - start));
        }
        if (stop > end) {
            twins[end] = std::vector<u8>(bytes.begin() + (end - start), bytes.end());
        }
    }
}

/// bbport: BB_PREUPLOAD — background upload of the game's GPU memory into the arena ahead of use.
/// 1 (run.sh default): only memory already resident in the arena that the game rewrote, and
/// textures from the arena only where it is resident: no new VRAM. 2: all of the game's GPU
/// memory, textures always from the arena (~3 GB more VRAM, the shared memory on a Steam Deck).
/// 0: off.
int PreuploadMode() {
    static const int mode = [] {
        const char* env = std::getenv("BB_PREUPLOAD");
        if (GuestInPlace()) {
            return 0; // the GPU reads the game's memory itself: nothing to upload
        }
        return env && (env[0] == '1' || env[0] == '2') ? env[0] - '0' : 0;
    }();
    return mode;
}
bool PreuploadEnabled() {
    return PreuploadMode() != 0;
}
} // namespace

/// On an integrated GPU (Steam Deck) VRAM is the same memory: everything stays in place there.
bool integrated_gpu = false;
/// bbport BB_GUEST_IN_PLACE: Garlic memory (type 3) is cached in VRAM, Onion in place.
/// bbport BB_GUEST_IN_PLACE optimizations, for A/B: VRAM copies uploaded by GPU copies from the
/// guest chunks (BB_CHUNK_UPLOADS=0: CPU staging), texture data bound in place whatever its type
/// (BB_INPLACE_TEXTURES=1; off: by type).
bool ChunkUploads() {
    static const bool on = [] {
        const char* env = std::getenv("BB_CHUNK_UPLOADS");
        return !(env && env[0] == '0');
    }();
    return on;
}
bool ChunkTextures() {
    static const bool on = [] {
        const char* env = std::getenv("BB_CHUNK_TEXTURES");
        return !(env && env[0] == '0');
    }();
    return on;
}
bool InPlaceTextures() {
    static const bool on = [] {
        // Off by default: sampled data looked smeared and ghosted with it (2026-10-04).
        const char* env = std::getenv("BB_INPLACE_TEXTURES");
        return env && env[0] == '1';
    }();
    return on;
}

/// bbport: the arena keeps the first binding of every block while the game runs (imported host
/// memory, NVIDIA): game data is read in place over the bus, never moved to VRAM and back, and
/// the few blocks outside the guest chunks get system memory, not VRAM. On NVIDIA (GTX 1660 Ti,
/// 615.71) the first blocks moved to VRAM held the GPU for 10 s and more, the desktop with it.
/// BB_FIXED_ARENA=1/0 forces it on/off (tests). Valid once the BufferCache checked the chunks.
bool FixedArena() {
    // Only sparse rebinding needs this NVIDIA workaround. The layer has ordinary chunk
    // buffers and VRAM mirrors, so fixing an arena that it does not use would disable all
    // its promotions on host-import GPUs (GTX 1660 Ti: zero mirrors and 10-15 FPS).
    if (BbGuestMemory::LayerMemory()) {
        return false;
    }
    static const bool on = [] {
        const char* env = std::getenv("BB_FIXED_ARENA");
        const bool fixed = env && *env ? env[0] != '0' : BbGuestMemory::HostImported();
        if (fixed && GuestInPlace()) {
            std::printf("Guest memory: the arena keeps its first bindings (game data read in place, "
                        "no copies in VRAM)\n");
        }
        return fixed;
    }();
    return on && GuestInPlace();
}

bool MixStats() {
    static const bool on = [] {
        const char* env = std::getenv("BB_RESIDENCY_MIX");
        return env && env[0] == '1';
    }();
    return on;
}

/// bbport BB_LAYER_MEMORY=1: the layer's memory module (gpu/layer) binds the game's memory: a
/// range in place is a range of its chunk's buffer, with separate VRAM mirrors and no sparse
/// arena. FixedArena must not prohibit those mirrors.
bool LayerMode() {
    return GuestInPlace() && BbGuestMemory::LayerMemory();
}

bool GarlicInVram() {
    static const bool on = [] {
        const char* env = std::getenv("BB_GARLIC_VRAM");
        return env ? env[0] != '0' : !integrated_gpu;
    }();
    return on && !FixedArena();
}

void DisableGuestInPlace() {
    Detail::guest_in_place.store(2, std::memory_order_relaxed);
    Detail::write_tracking.store(0, std::memory_order_relaxed); // recomputed: now on
}

bool Detail::ComputeWriteTracking() {
    static const bool forced = [] {
        const char* env = std::getenv("BB_WRITE_TRACKING");
        return env && env[0] == '1';
    }();
    const bool on = forced || !GuestInPlace();
    write_tracking.store(on ? 1 : 2, std::memory_order_relaxed);
    return on;
}

bool WriteVerify() {
    static const bool on = [] {
        const char* env = std::getenv("BB_WRITE_VERIFY");
        return env && env[0] == '1';
    }();
    return on && !WriteTracking();
}

bool ConstantsInPlace() {
    static const bool on = [] {
        const char* env = std::getenv("BB_CONSTANTS_IN_PLACE");
        return env && env[0] == '1';
    }();
    return GuestInPlace() && on != BbToggle::Experiment(1);
}

bool Detail::ComputeGuestInPlace() {
    // 1: the in-place model (BB_GUEST_IN_PLACE=1, the PC path). 3: BB_UMA=1 with it: copy mode, with
    // read-only bindings in shared granules bound through the granules' buffers (UmaActive). Asked
    // for here; the buffer cache's probes (BbGuestMemory::Usable) turn it off before anything is
    // shared if they fail.
    static const u8 wanted = [] {
        const char* env = std::getenv("BB_GUEST_IN_PLACE");
        const bool enabled = env && env[0] == '1';
        if (enabled && BbGuestMemory::UmaRequested()) {
            std::printf("Guest memory: BB_UMA=1: copy mode (BB_GUEST_IN_PLACE=0) except for read-only "
                        "bindings in granules shared with the GPU, bound through the granules' own "
                        "buffers (never sparse-bound into the arena)\n");
            return u8{3};
        }
        if (enabled) {
            std::printf("Guest memory: the GPU uses the game's direct memory in place "
                        "(BB_GUEST_IN_PLACE=1)\n");
        }
        return enabled ? u8{1} : u8{2};
    }();
    // DisableGuestInPlace may have run first: it stays off then.
    u8 expected = 0;
    guest_in_place.compare_exchange_strong(expected, wanted, std::memory_order_relaxed);
    return guest_in_place.load(std::memory_order_relaxed) == 1;
}

static constexpr size_t GDS_BUFFER_SIZE = 64_KB;
/// The stream ring: 128 MiB, 32 on Android (a frame streams about 0.4 MiB; a request waits for
/// the GPU to pass the region it would overwrite, StreamBuffer::WaitPendingOperations);
/// BB_STREAM_BUFFER_MB another size.
static size_t StreamBufferSize() {
    const char* env = std::getenv("BB_STREAM_BUFFER_MB");
    const u64 mb = env ? std::strtoull(env, nullptr, 10) : 0;
#ifdef __ANDROID__
    return (mb ? mb : 32ull) << 20;
#else
    return (mb ? mb : 128ull) << 20;
#endif
}

static constexpr auto ARENA_USAGE =
    vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
    vk::BufferUsageFlagBits::eUniformBuffer | vk::BufferUsageFlagBits::eStorageBuffer |
    vk::BufferUsageFlagBits::eIndexBuffer | vk::BufferUsageFlagBits::eVertexBuffer |
    vk::BufferUsageFlagBits::eIndirectBuffer | vk::BufferUsageFlagBits::eShaderDeviceAddress;

std::optional<u32> FindMemoryType(const vk::PhysicalDeviceMemoryProperties& properties,
                                  vk::MemoryPropertyFlags wanted, u32 memory_type_bits) {
    for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
        if (((memory_type_bits >> i) & 1) == 0) {
            continue;
        }
        const auto flags = properties.memoryTypes[i].propertyFlags;
        if ((flags & wanted) == wanted) {
            return i;
        }
    }
    return std::nullopt;
}

/// bbport: arenas without sparse binding (plain buffers that own their memory) wherever the driver
/// has no sparse buffers: PanVK on Mali with kbase, and Turnip on Adreno 6xx such as the 650 (it
/// reports sparseBinding = sparseResidencyBuffer = 0 yet creates sparse buffers, and the first
/// vkQueueBindSparse lost the device: GitHub issue #10). BB_NONSPARSE_ARENAS=1/0 forces it on/off
/// on any GPU (tests).
static bool WantNonSparseArenas(const Vulkan::Instance& instance) {
    const char* env = std::getenv("BB_NONSPARSE_ARENAS");
    if (env && *env) {
        return env[0] != '0';
    }
    return !instance.HasSparseBuffers();
}

BufferCache::BufferCache(const Vulkan::Instance& instance_, Vulkan::Scheduler& scheduler_,
                         Vulkan::Runtime& runtime_, AmdGpu::Liverpool* liverpool_,
                         TextureCache& texture_cache_, PageManager& tracker)
    : instance{instance_}, scheduler{scheduler_}, runtime{runtime_},
      staging_pool{runtime_.GetStagingPool()}, liverpool{liverpool_},
      memory{Core::Memory::Instance()}, texture_cache{texture_cache_},
      memory_tracker{std::make_unique<MemoryTracker>(tracker)}, page_manager{tracker},
      stream_buffer{instance, scheduler, MemoryType::Stream, StreamBufferSize()},
      gds_buffer{instance, 0, GDS_BUFFER_SIZE, MemoryType::Stream, "GDS Buffer"},
      memory_semaphore{instance} {
    integrated_gpu = instance.IsIntegrated();
    non_sparse_arenas = WantNonSparseArenas(instance);
    Detail::non_sparse_arenas.store(non_sparse_arenas, std::memory_order_relaxed);
    if (BbGuestMemory::UmaRequested()) {
        // bbport BB_UMA: needs the sparse arena (non_sparse_arenas is known now); logs why not.
        (void)BbGuestMemory::UmaEligible(instance);
    }
    if (non_sparse_arenas && BbGuestMemory::UnifiedEligible(instance)) {
        // bbport BB_UNIFIED=1: the chunks are bound by the layer's memory module, not into a sparse
        // arena; ranges outside the chunks keep the arenas that own their memory (Backed).
        std::printf("Guest memory: BB_UNIFIED=1: arenas without sparse binding stay for ranges outside "
                    "the direct memory chunks; the chunks are used in place through the layer\n");
    } else if (non_sparse_arenas) {
        // bbport: the in-place modes bind guest memory chunks into a sparse arena (LayerMode and
        // FixedArena need GuestInPlace): off before anything reads GuestInPlace().
        if (const char* in_place = std::getenv("BB_GUEST_IN_PLACE"); in_place && in_place[0] == '1') {
            std::printf("Guest memory: BB_GUEST_IN_PLACE=1 ignored: arenas without sparse binding\n");
        }
        DisableGuestInPlace();
    }
    // bbport: the PC memory model needs the game's direct memory in dma-buf chunks the runtime can
    // map at any offset (BbGuestMemory::Usable), and an AMD GPU for now (PcModelGpu). Without
    // them it is off, as BB_GUEST_IN_PLACE=0.
    // bbport BB_UMA: the same calls run its eligibility and probes (Usable -> UmaUsable): a failure
    // turns UMA off here, before the first binding exists (UmaActive false: copy mode throughout).
    if ((GuestInPlace() || UmaActive()) &&
        (!BbGuestMemory::PcModelGpu(instance) || !BbGuestMemory::Usable(instance))) {
        const bool uma = UmaActive();
        DisableGuestInPlace();
        std::printf("Guest memory: the %s is off with this driver%s%s; the GPU uses "
                    "copies in VRAM (as BB_GUEST_IN_PLACE=0)\n",
                    uma ? "unified memory (BB_UMA)" : "PC memory model",
                    *BbGuestMemory::FallbackReason() ? ": " : "", BbGuestMemory::FallbackReason());
    }
    // Hooks in the game's own code, from its profile (games/). BB_GUEST_HOOKS=0: none, as for a
    // game the port knows nothing about.
    const char* hooks_env = std::getenv("BB_GUEST_HOOKS");
    const Game::Profile* game = Game::Active();
    if (GuestInPlace() && game && game->install_hooks && !(hooks_env && hooks_env[0] == '0')) {
        static BufferCache* hooked_cache = this;
        game->install_hooks(Game::CoreServices{
            .fresh_range = [](u64 address, u64 size) { hooked_cache->NoteFreshRange(address, size); },
        });
    } else if (GuestInPlace() && game) {
        std::printf("Guest hooks: off (BB_GUEST_HOOKS=0): nothing in the game's own code is hooked\n");
    }
    if (LayerMode()) {
        BbLayer::GpuMemory::Get().SetTranslate(&LayerTranslate);
        std::printf("Guest memory: the layer's memory module binds the game's memory in place "
                    "(chunk buffers, no sparse arena for it; BB_LAYER_MEMORY=1)\n");
    }
    const std::array<u32, 2> families = {instance.GetGraphicsQueueFamilyIndex(),
                                         instance.GetReadbackQueueFamilyIndex()};
    const bool shared = bool(instance.GetReadbackQueue()); // as Buffer creates the arenas
    const auto device = instance.GetDevice();
    if (non_sparse_arenas) {
        // bbport: no sparse probe: an arena is a plain buffer with its own memory, so its size is
        // bound by the buffer and allocation limits. The page (VA granule of one arena) is
        // 128 MiB, BB_NONSPARSE_ARENA_MB=N (a power of two, 128..4096) for another: memory is
        // committed for a whole page the first time the game touches it, and a request spanning
        // more than two pages is refused (GetArena), so smaller pages are not allowed.
        const auto pdev = instance.GetPhysicalDevice();
        vk::PhysicalDeviceMaintenance3Properties m3;
        vk::PhysicalDeviceMaintenance4Properties m4;
        vk::PhysicalDeviceProperties2 props2;
        props2.pNext = &m3;
        m3.pNext = &m4;
        pdev.getProperties2(&props2);
        max_arena_bytes = std::min<u64>({m4.maxBufferSize, m3.maxMemoryAllocationSize, 4_GB});
        ASSERT_MSG(max_arena_bytes >= (u64{1} << MIN_ARENA_PAGE_BITS),
                   "The driver takes no buffer or allocation of 128 MiB or more");
        u64 page_mib = u64{1} << (MIN_ARENA_PAGE_BITS - 20);
        if (const char* env = std::getenv("BB_NONSPARSE_ARENA_MB"); env && *env) {
            page_mib = std::strtoull(env, nullptr, 10);
        }
        page_mib = std::bit_floor(std::clamp<u64>(page_mib, u64{1} << (MIN_ARENA_PAGE_BITS - 20),
                                                  u64{1} << (MAX_ARENA_PAGE_BITS - 20)));
        arena_page_bits = std::min<u64>(std::bit_width(page_mib << 20) - 1,
                                        std::bit_width(max_arena_bytes) - 1);
        // A request over two pages makes one arena of two pages: keep it within the limits.
        if ((u64{2} << arena_page_bits) > max_arena_bytes && arena_page_bits > MIN_ARENA_PAGE_BITS) {
            --arena_page_bits;
        }
        arena_page_size = u64{1} << arena_page_bits;
        num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
        address_space.assign(num_arena_pages, nullptr);
        std::printf("GPU limits: maxMemoryAllocationSize=%llu maxBufferSize=%llu\n",
                    static_cast<unsigned long long>(m3.maxMemoryAllocationSize),
                    static_cast<unsigned long long>(m4.maxBufferSize));
        std::printf("Buffer cache: no sparse binding (the driver has none, or BB_NONSPARSE_ARENAS=1): arenas "
                    "of %llu MiB backed when created\n",
                    static_cast<unsigned long long>(arena_page_size >> 20));
    }
    if (!non_sparse_arenas) {
        // bbport: which sparse buffer sizes the driver takes (the stock Adreno driver refuses 4 GiB).
        const auto make_ci = [&](u64 size) {
            return vk::BufferCreateInfo{
                .flags = vk::BufferCreateFlagBits::eSparseBinding |
                         vk::BufferCreateFlagBits::eSparseResidency,
                .size = size,
                .usage = ARENA_USAGE,
                .sharingMode = shared ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
                .queueFamilyIndexCount = shared ? 2u : 0u,
                .pQueueFamilyIndices = shared ? families.data() : nullptr,
            };
        };
        const auto pdev = instance.GetPhysicalDevice();
        vk::PhysicalDeviceMaintenance3Properties m3;
        vk::PhysicalDeviceMaintenance4Properties m4;
        vk::PhysicalDeviceProperties2 props2;
        props2.pNext = &m3;
        m3.pNext = &m4;
        pdev.getProperties2(&props2);
        const auto& limits = props2.properties.limits;
        std::printf("GPU limits: sparseAddressSpaceSize=%llu maxStorageBufferRange=%u "
                    "maxMemoryAllocationCount=%u maxMemoryAllocationSize=%llu maxBufferSize=%llu\n",
                    static_cast<unsigned long long>(limits.sparseAddressSpaceSize),
                    limits.maxStorageBufferRange, limits.maxMemoryAllocationCount,
                    static_cast<unsigned long long>(m3.maxMemoryAllocationSize),
                    static_cast<unsigned long long>(m4.maxBufferSize));
        const auto& mem = instance.GetMemoryProperties();
        for (u32 i = 0; i < mem.memoryHeapCount; ++i) {
            std::printf("GPU heap %u: %llu MiB flags=%#x\n", i,
                        static_cast<unsigned long long>(mem.memoryHeaps[i].size >> 20),
                        static_cast<u32>(mem.memoryHeaps[i].flags));
        }
        constexpr u64 probe_sizes[] = {8_GB, 4_GB, 2_GB, 1_GB, 512_MB, 256_MB, 128_MB};
        max_arena_bytes = 0;
        for (const u64 size : probe_sizes) {
            const auto ci = make_ci(size);
            const auto [result, probe] = device.createBuffer(ci);
            std::printf("Sparse arena probe %llu MiB: %s\n",
                        static_cast<unsigned long long>(size >> 20), vk::to_string(result).c_str());
            if (result == vk::Result::eSuccess) {
                device.destroyBuffer(probe);
                max_arena_bytes = std::max(max_arena_bytes, size);
            }
        }
        ASSERT_MSG(max_arena_bytes >= (u64{1} << MIN_ARENA_PAGE_BITS),
                   "The driver takes no sparse buffer of 128 MiB or more");
        arena_page_bits = std::min<u64>(MAX_ARENA_PAGE_BITS, std::bit_width(max_arena_bytes) - 1);
        // A request over two pages makes one arena of two pages: keep it within what was seen to
        // work. 4 GiB stays wherever it works (as before).
        if (arena_page_bits < MAX_ARENA_PAGE_BITS && (u64{2} << arena_page_bits) > max_arena_bytes &&
            arena_page_bits > MIN_ARENA_PAGE_BITS) {
            --arena_page_bits;
        }
        arena_page_size = u64{1} << arena_page_bits;
        num_arena_pages = u64{1} << (ADDRESS_SPACE_BITS - arena_page_bits);
        address_space.assign(num_arena_pages, nullptr);
        std::printf("Sparse arenas: page %llu MiB, largest buffer accepted %llu MiB\n",
                    static_cast<unsigned long long>(arena_page_size >> 20),
                    static_cast<unsigned long long>(max_arena_bytes >> 20));
    }
    const vk::BufferCreateInfo probe_ci = {
        .flags = non_sparse_arenas ? vk::BufferCreateFlags{}
                                   : vk::BufferCreateFlagBits::eSparseBinding |
                                         vk::BufferCreateFlagBits::eSparseResidency,
        .size = arena_page_size,
        .usage = ARENA_USAGE,
        .sharingMode = shared ? vk::SharingMode::eConcurrent : vk::SharingMode::eExclusive,
        .queueFamilyIndexCount = shared ? 2u : 0u,
        .pQueueFamilyIndices = shared ? families.data() : nullptr,
    };
    const vk::DeviceBufferMemoryRequirements req_info = {
        .pCreateInfo = &probe_ci,
    };
    const auto reqs = device.getBufferMemoryRequirements(req_info).memoryRequirements;
    block_size = Common::AlignUp(std::max<u64>(reqs.alignment, MIN_BLOCK_SIZE), reqs.alignment);
    ASSERT_MSG(std::popcount(block_size) == 1, "Sparse block size {} is not a power of 2",
               block_size);
    block_shift = std::bit_width(block_size) - 1;
    blocks_per_arena_page = arena_page_size / block_size;
    blocks_per_arena_page_shift = arena_page_bits - block_shift;
    BbLayer::GpuMemory::Get().SetBlockShift(static_cast<u32>(block_shift));
    group_use.assign(u64{1} << (ADDRESS_SPACE_BITS - USE_GROUP_BITS), 0);
    group_demoted.assign(group_use.size(), 0);
    group_tick.assign(group_use.size(), 0);
    if (CopyQueueEnabled()) {
        copy_fifo_seq.assign(u64{1} << (ADDRESS_SPACE_BITS - block_shift), 0);
    }
    layer_group_use.assign(group_use.size(), 0);
    if (non_sparse_arenas) {
        // The type the arena's memory is allocated from (Buffer, MemoryType::Backed): device-local
        // (Mali is UMA: also host-visible), else the first type the buffer accepts.
        ASSERT_MSG(reqs.memoryTypeBits != 0, "No memory type takes the arena buffer");
        arena_memory_type_index =
            FindMemoryType(instance.GetMemoryProperties(),
                           vk::MemoryPropertyFlagBits::eDeviceLocal, reqs.memoryTypeBits)
                .value_or(static_cast<u32>(std::countr_zero(reqs.memoryTypeBits)));
    } else {
        arena_memory_type_index =
            FindMemoryType(instance.GetMemoryProperties(),
                           vk::MemoryPropertyFlagBits::eDeviceLocal, reqs.memoryTypeBits)
                .value();
    }
    arena_memory_type_bits = reqs.memoryTypeBits;
    {
        const auto& properties = instance.GetMemoryProperties();
        for (u32 i = 0; i < properties.memoryTypeCount; ++i) {
            const auto flags = properties.memoryTypes[i].propertyFlags;
            if (((reqs.memoryTypeBits >> i) & 1) && !(flags & vk::MemoryPropertyFlagBits::eDeviceLocal) &&
                (flags & vk::MemoryPropertyFlagBits::eHostVisible)) {
                arena_fallback_type_index = i;
                break;
            }
        }
    }

    const u64 bda_pagetable_size =
        (blocks_per_arena_page * num_arena_pages) * sizeof(vk::DeviceAddress) *
        (LayerActive() ? 2 : 1);
    fault_manager = std::make_unique<FaultManager>(instance, scheduler, *this, block_shift,
                                                   blocks_per_arena_page * num_arena_pages);
    // bbport: the page table has an entry for every block of the 40-bit address space: 512 MiB,
    // all of it allocated and cleared, while the game's blocks fill a few MiB of it (on a 12 GB
    // phone, where GPU memory is the system's RAM). In copy mode (the phones) with sparse
    // residency that reads unbound memory as zero (Turnip: residencyNonResidentStrict), it is a
    // sparse buffer instead: a page of it is bound when an entry in it is first written
    // (EnsureBdaTablePages), and an unbound entry reads 0, "not resident", as a cleared one did.
    // BB_SPARSE_BDA_TABLE=0: the full table as before. Off unless BB_VRAM_COPY_QUEUE=1 (it comes
    // with the queue); BB_SPARSE_BDA_TABLE=1 turns it on without it.
    const char* sparse_env = std::getenv("BB_SPARSE_BDA_TABLE");
    const bool sparse_wanted =
        sparse_env && sparse_env[0] ? sparse_env[0] != '0' : CopyQueueEnabled();
    // bbport BB_UMA: copy mode (GuestInPlace() is false): a sparse table as there.
    sparse_bda_table =
        !non_sparse_arenas && !GuestInPlace() && !LayerActive() && sparse_wanted &&
        instance.GetPhysicalDevice().getProperties().sparseProperties.residencyNonResidentStrict;
    bda_pagetable_buffer = std::make_unique<Buffer>(
        instance, 0, bda_pagetable_size,
        sparse_bda_table ? MemoryType::Sparse : MemoryType::DeviceLocal, "BDA Page Table Buffer");
    if (sparse_bda_table) {
        const auto reqs =
            instance.GetDevice().getBufferMemoryRequirements(bda_pagetable_buffer->Handle());
        bda_table_page = std::max<u64>(reqs.alignment, 4_KB);
        const auto& types = instance.GetMemoryProperties();
        bda_table_type = ~0u;
        for (u32 i = 0; i < types.memoryTypeCount; ++i) {
            if (!((reqs.memoryTypeBits >> i) & 1)) {
                continue;
            }
            if (bda_table_type == ~0u || (types.memoryTypes[i].propertyFlags &
                                          vk::MemoryPropertyFlagBits::eDeviceLocal)) {
                bda_table_type = i;
                if (types.memoryTypes[i].propertyFlags & vk::MemoryPropertyFlagBits::eDeviceLocal) {
                    break;
                }
            }
        }
        bda_table_bound.assign((bda_pagetable_size + bda_table_page - 1) / bda_table_page, 0);
        std::printf("Buffer cache: BDA page table sparse (%llu MiB of entries, pages of %llu KiB "
                    "bound when written; BB_SPARSE_BDA_TABLE=0: all of it)\n",
                    (unsigned long long)(bda_pagetable_size >> 20),
                    (unsigned long long)(bda_table_page >> 10));
    } else {
        runtime.FillBuffer(bda_pagetable_buffer.get(), 0u, bda_pagetable_size, 0u);
    }
    // bbport BB_UMA: shared granules the game released, or that nothing binds in place any more,
    // go back to the memfd (UmaDemoterLoop). UMA is decided by now (the probes ran above).
    // The runtime gets the granule allocator after this (BbGuestMemory::Install): the table is sized
    // for the largest direct memory the runtime takes (BB_DMEM_MB, 16 GiB).
    if (UmaActive() && UmaDemoteEnabled()) {
        uma_granule_total = static_cast<std::size_t>((u64{16} << 30) / BbGuestMemory::UmaGranuleBytes());
        uma_demoted_second = std::make_unique<std::atomic<u32>[]>(uma_granule_total);
        uma_demoter = std::jthread([this](std::stop_token stop) { UmaDemoterLoop(stop); });
    }
}

void BufferCache::EnsureBdaTablePages(u64 offset, u64 size) {
    if (!sparse_bda_table || size == 0) {
        return;
    }
    const u64 last = (offset + size - 1) / bda_table_page;
    for (u64 page = offset / bda_table_page; page <= last; ++page) {
        if (bda_table_bound[page]) {
            continue;
        }
        const auto memory = Vulkan::Check(instance.GetDevice().allocateMemory(
            {.allocationSize = bda_table_page, .memoryTypeIndex = bda_table_type}));
        BbStats::device_alloc_bytes.fetch_add(bda_table_page, std::memory_order_relaxed);
        // Bound before this submission runs (SubmitPendingArenaBinds), then cleared: new
        // memory holds whatever it held. The entries' copy is recorded after the clear.
        BindsForArena(bda_pagetable_buffer.get())
            ->binds.emplace_back(vk::SparseMemoryBind{
                .resourceOffset = page * bda_table_page,
                .size = bda_table_page,
                .memory = memory,
                .memoryOffset = 0,
            });
        runtime.FillBuffer(bda_pagetable_buffer.get(), page * bda_table_page, bda_table_page, 0u);
        bda_table_bound[page] = 1;
        ++bda_table_pages;
        if ((bda_table_pages & (bda_table_pages - 1)) == 0) {
            std::printf("Buffer cache: BDA page table: %llu pages bound (%llu KiB)\n",
                        (unsigned long long)bda_table_pages,
                        (unsigned long long)((bda_table_pages * bda_table_page) >> 10));
        }
    }
}

BufferCache::~BufferCache() {
    // bbport BB_UMA: the demoter uses the scheduler and the granule table: stopped first.
    if (uma_demoter.joinable()) {
        uma_demoter.request_stop();
        uma_demoter.join();
    }
    // bbport arena repack: its buffers over residency chunks, its pool and semaphore.
    {
        const auto device = instance.GetDevice();
        for (const auto& [memory, helper] : repack_helpers) {
            device.destroyBuffer(helper);
        }
        repack_helpers.clear();
        if (repack_pool) {
            device.destroyCommandPool(repack_pool);
        }
        if (repack_semaphore) {
            device.destroySemaphore(repack_semaphore);
        }
    }
    if (evicted_memory) {
        instance.GetDevice().freeMemory(evicted_memory);
        BbStats::device_free_bytes.fetch_add(block_size, std::memory_order_relaxed);
    }
}

void BufferCache::InvalidateMemory(VAddr device_addr, u64 size, bool assume_locks) {
    if (LayerMode()) {
        LayerNoteCpuWrite(device_addr, size);
    }
    memory_tracker->InvalidateRegion(device_addr, size, [this, device_addr, size, assume_locks] {
        ReadMemory(device_addr, size, true, assume_locks);
    });
}

// bbport: the game fills its per-frame buffers (constants, skinning output) sequentially and
// every 4 KiB page cost a protection fault (~110k/s in Hunter's Nightmare, a fifth of each
// render worker's time in the kernel). A fault unprotects the aligned window around it instead;
// pages marked CPU-modified without being written only cost an upload when bound.
// Item: context = BufferCache, source = guest address, destination = host pointer, size,
// extra = the Buffer whose mapping holds the destination (flushed after the copy).
void BufferCache::RunGuestCopy(const BbCopy::Item& item) {
    auto* cache = static_cast<BufferCache*>(item.context);
    auto* dst = reinterpret_cast<u8*>(item.destination);
    cache->memory->CopySparseMemory(item.source, dst, item.size);
    auto* buffer = reinterpret_cast<Buffer*>(item.extra);
    buffer->Flush(dst - buffer->mapped_data.data(), item.size);
}

// Small guest copies run on the recording thread (it spins for work: no wakeup, and it is
// idle most of the time); PoolSmallCopies (toggle 524288) batches them for the copy threads.
// Each source is noted once the copy is queued (a WaitHostCopies started after the note covers it).
void BufferCache::SmallGuestCopy(const BbCopy::Item& item) {
    // bbport BB_TEX_HOME: the copy may run on another thread, which must not meet homed pages.
    BbTexHome::BeforeAccess(item.source, item.size);
    if (!scheduler.IsRecordingDeferred()) {
        // bbport: commands recorded on this thread (direct mode: the draw or dispatch after the
        // upscaler's passes; or BB_VK_RECORD_THREAD=0): the copy runs now, before the commands
        // that read it. In this thread's copy batch it ran at the next submission at the
        // earliest, possibly after a WRITE_DATA had changed its source (that wait runs only the
        // GpuComm thread's own batch). Suspected in the vertex explosions with
        // BB_VK_RECORD_THREAD=0 (issue #39).
        item.run(item);
    } else if (!BbToggle::Disabled(BbToggle::PoolSmallCopies)) {
        scheduler.RecordHostCopy([item] { item.run(item); });
    } else {
        BbCopy::QueueCopy(item);
    }
    scheduler.NoteHostCopySource(item.source, item.size);
}

u64 BufferCache::FaultWindowBytes() {
    return FaultWindowBytesFromEnv(); // shared with RegionManager's hot pages
}

void BufferCache::ExtendWriteFault(VAddr device_addr, u64 guest_rip) {
    if (GuestInPlace()) {
        NoteCpuWrite(device_addr, guest_rip);
    }
    const u64 window = FaultWindowBytes();
    if (window <= TRACKER_BYTES_PER_PAGE || BbToggle::Disabled(BbToggle::FaultWindow)) {
        return;
    }
    memory_tracker->ExtendWriteFault(Common::AlignDown(device_addr, window), window);
}

void BufferCache::ReadMemory(VAddr device_addr, u64 size, bool is_write, bool assume_locks) {
    BbStats::readbacks.fetch_add(1, std::memory_order_relaxed);
    std::array<char, 16> requester{};
    if (Readbacks()) {
        pthread_getname_np(pthread_self(), requester.data(), requester.size());
    }
    const auto flush_request = [this, device_addr, size, is_write, requester] {
        readback_requester = requester.data();
        readback_is_write = is_write;
        const u32 first_block = device_addr >> block_shift;
        const u32 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);

        // GPU-modified ranges come as many small scattered islands,
        // so the download is widened to a window around the request
        constexpr u64 WindowSize = 512_KB;
        const VAddr arena_end = arena->cpu_addr + arena->size_bytes;
        const VAddr window_start =
            std::max<VAddr>(Common::AlignDown(device_addr, WindowSize), arena->cpu_addr);
        const VAddr window_end = std::min<VAddr>(
            std::max<VAddr>(window_start + WindowSize, device_addr + size), arena_end);
        // bbport (BB_GPU_WRITE_TWINS): bytes the GPU is still writing on the faulting page are
        // twinned instead of waited for (see TwinsEnabled).
        if (is_write && TwinsEnabled()) {
            const VAddr page_begin = Common::AlignDown(device_addr, TRACKER_BYTES_PER_PAGE);
            const VAddr page_end = Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE);
            u64 tick = 0, gpu_bytes = 0;
            gpu_modified_ranges.ForEachInRange(page_begin, page_end - page_begin,
                                               [&](VAddr start, VAddr end) {
                                                   gpu_bytes += end - start;
                                                   tick = std::max(tick, WriteTicks().Newest(
                                                                             start, end - start));
                                               });
            if (gpu_bytes != 0 && gpu_bytes <= TwinsMaxBytes() && tick != 0 &&
                !scheduler.IsFree(tick)) {
                {
                    std::scoped_lock lk{twins_mutex};
                    gpu_modified_ranges.ForEachInRange(
                        page_begin, page_end - page_begin, [&](VAddr start, VAddr end) {
                            // Parts with a twin keep their older snapshot: the guest bytes may
                            // have been written since it was taken.
                            ForEachTwinRun(start, end, [&](VAddr from, VAddr to, TwinRun run) {
                                if (run == TwinRun::None) {
                                    // The backing view: the page may be read-protected.
                                    std::vector<u8> bytes(to - from);
                                    Core::Memory::Instance()->ReadBacking(from, bytes.data(),
                                                                          to - from);
                                    twins[from] = std::move(bytes);
                                }
                            });
                        });
                }
                memory_tracker->MarkRegionAsCpuModified(device_addr, size);
                twin_faults.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        // bbport (BB_GPU_WRITE_TWINS): the window around the fault is downloaded only when the GPU has
        // done its writes there; else just the faulting page (the other pages stay GPU-modified
        // and protected), instead of waiting for GPU writes that have nothing to do with it.
        VAddr download_start = window_start, download_end = window_end;
        if (is_write && TwinsEnabled()) {
            u64 window_tick = 0;
            gpu_modified_ranges.ForEachInRange(
                window_start, window_end - window_start, [&](VAddr start, VAddr end) {
                    window_tick = std::max(window_tick, WriteTicks().Newest(start, end - start));
                });
            if (window_tick != 0 && !scheduler.IsFree(window_tick)) {
                download_start = Common::AlignDown(device_addr, TRACKER_BYTES_PER_PAGE);
                download_end = Common::AlignUp(device_addr + size, TRACKER_BYTES_PER_PAGE);
            }
        }
        DownloadMemory(arena, download_start, download_end - download_start);
        if (is_write) {
            memory_tracker->MarkRegionAsCpuModified(device_addr, size);
        }
    };
    if (assume_locks) {
        flush_request();
    } else {
        liverpool->SendCommand<true>(std::move(flush_request));
    }
}

bool BufferCache::LayerReadTrapHit(VAddr address, bool assume_locks) {
    if (!(BbLayer::WriteTraps::Reasons(address) & BbLayer::WriteTraps::VramData)) {
        return false;
    }
    layer_read_trap_hits.fetch_add(1, std::memory_order_relaxed);
    if (assume_locks) {
        LayerCopyBackForCpu(address);
    } else {
        liverpool->SendCommand<true>([this, address] { LayerCopyBackForCpu(address); });
    }
    return true;
}

void BufferCache::LayerCopyBackForCpu(VAddr address) {
    if (!(BbLayer::WriteTraps::Reasons(address) & BbLayer::WriteTraps::VramData)) {
        return; // copied back meanwhile
    }
    // The GPU's data in the block's VRAM copy (one readback for the block, not for each page),
    // once the GPU has written it: on the readback queue, without waiting for the queued frames.
    const VAddr from = Common::AlignDown(address, block_size);
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    boost::container::small_vector<VAddr, 8> guests;
    const Buffer* mirror_buffer = nullptr;
    u64 total = 0, tick = 0;
    if (const auto mirror = BbLayer::GpuMemory::Get().MirrorAt(from)) {
        mirror_buffer = static_cast<const Buffer*>(mirror->owner);
        gpu_modified_ranges.ForEachInRange(from, block_size, [&](VAddr start, VAddr end) {
            copies.push_back({mirror_buffer->Offset(start), total, end - start});
            guests.push_back(start);
            total += Common::AlignUp(end - start, 64);
            tick = std::max(tick, WriteTicks().Newest(start, end - start));
        });
    }
    bool copied = copies.empty();
    if (!copies.empty()) {
        if (tick != 0 && !scheduler.IsFree(tick)) {
            scheduler.Wait(tick); // submitted, and done
        }
        auto& readback = SharedReadback(instance);
        if (readback.Available() && !BbToggle::Disabled(BbToggle::ReadbackQueue)) {
            std::scoped_lock lk{fast_readback_mutex};
            if (const u8* data = readback.Copy(mirror_buffer, copies, total,
                                               scheduler.GetWorkSemaphore()->Handle(), tick)) {
                for (size_t i = 0; i < copies.size(); ++i) {
                    memory->TryWriteBacking(std::bit_cast<u8*>(guests[i]),
                                            data + copies[i].dstOffset, copies[i].size);
                }
                copied = true;
            }
        }
        if (copied) {
            gpu_modified_ranges.Subtract(from, block_size);
        } else {
            // No readback queue: a copy in stream order, waited for.
            LayerCopyBack(from >> block_shift, (from >> block_shift) + 1);
            scheduler.Finish();
        }
        layer_read_trap_bytes.fetch_add(total, std::memory_order_relaxed);
    } else if (layer_copy_back_tick != 0 && !scheduler.IsFree(layer_copy_back_tick)) {
        scheduler.Wait(layer_copy_back_tick); // a copy back recorded is not done yet
    }
    std::scoped_lock lk{layer_read_trap_mutex};
    BbLayer::WriteTraps::Set(from, block_size, BbLayer::WriteTraps::VramData, false);
    layer_read_trapped.Subtract(from, block_size);
}

void BufferCache::DownloadMemory(const Buffer* arena, VAddr device_addr, u64 size) {
    boost::container::small_vector<vk::BufferCopy, 1> copies;
    u64 total_size_bytes = 0;
    const VAddr arena_base = arena->cpu_addr;
    memory_tracker->ForEachDownloadRange<false>(device_addr, size, [&](u64 address, u64 size) {
        const auto add_download = [&](VAddr start, VAddr end) {
            const u64 new_offset = start - arena_base;
            const u64 new_size = end - start;
            copies.push_back(vk::BufferCopy{
                .srcOffset = new_offset,
                .dstOffset = total_size_bytes,
                .size = new_size,
            });
            // Align up to avoid cache conflicts
            constexpr u64 align = 64ULL;
            constexpr u64 mask = ~(align - 1ULL);
            total_size_bytes += (new_size + align - 1) & mask;
        };
        gpu_modified_ranges.TakeInRange(address, size, add_download);
    });
    if (total_size_bytes == 0) {
        return;
    }
    const auto write_range = [&](VAddr guest, const u8* src, u64 bytes) {
        BbFreeCheck::Check(guest, bytes, src, BbFreeCheck::BufferDownload);
        memory->TryWriteBacking(std::bit_cast<u8*>(guest), src, bytes);
    };
    const auto write_back = [&](const u8* data, u64 data_offset) {
        std::unique_lock twins_lock{twins_mutex, std::defer_lock};
        if (TwinsEnabled()) {
            twins_lock.lock();
        }
        for (const auto& copy : copies) {
            const VAddr guest = arena_base + copy.srcOffset;
            const u8* src = data + (copy.dstOffset - data_offset);
            if (!TwinsEnabled() || twins.empty()) {
                write_range(guest, src, copy.size);
                continue;
            }
            // bbport (BB_GPU_WRITE_TWINS): guest bytes written since their twin was made stay;
            // the page is CPU-modified, so its next upload carries them to the arena.
            ForEachTwinRun(guest, guest + copy.size, [&](VAddr from, VAddr to, TwinRun run) {
                if (run != TwinRun::Changed) {
                    write_range(from, src + (from - guest), to - from);
                }
            });
            EraseTwins(guest, guest + copy.size);
        }
    };
    const auto wait_start = std::chrono::steady_clock::now();
    const u64 tick_before = scheduler.CurrentTick();
    // bbport: the readback queue copies the data once the GPU has done the newest write into
    // it (waiting for that submission only when it is still queued); the graphics queue would
    // first run all queued work (~a frame: 20-30 ms stutters whenever the game wrote into
    // memory a GPU pass had written).
    u64 write_tick = 0;
    for (const auto& copy : copies) {
        write_tick = std::max(write_tick, WriteTicks().Newest(arena_base + copy.srcOffset, copy.size));
    }
    const bool write_done = write_tick != 0 && scheduler.IsFree(write_tick);
    bool fast = false;
    auto& readback = SharedReadback(instance);
    if (write_tick != 0 && readback.Available() && !BbToggle::Disabled(BbToggle::ReadbackQueue)) {
        if (!write_done) {
            scheduler.Wait(write_tick);
        }
        {
            std::scoped_lock lk{fast_readback_mutex};
            if (const u8* data = readback.Copy(arena, copies, total_size_bytes,
                                               scheduler.GetWorkSemaphore()->Handle(),
                                               write_tick)) {
                write_back(data, 0);
                fast = true;
            }
        }
    }
    if (!fast) {
        const auto download =
            staging_pool.Request(total_size_bytes, VideoCore::MemoryType::HostCached);
        for (auto& copy : copies) {
            copy.dstOffset += download.offset;
        }
        runtime.CopyBuffer(arena, download.buffer, copies);
        scheduler.Finish();
        download.buffer->Invalidate(download.offset, download.size);
        write_back(download.mapped, download.offset);
    }
    if (auto* log = Readbacks()) {
        const auto now = std::chrono::steady_clock::now();
        std::scoped_lock lk{log->mutex};
        std::fprintf(log->file, "%.4f,%s,%#llx,%llu,%llu,%zu,%d,%.3f,%lld,%d,%d\n",
                     std::chrono::duration<double>(now - log->start).count(), readback_requester,
                     (unsigned long long)device_addr, (unsigned long long)(size >> 10),
                     (unsigned long long)(total_size_bytes >> 10), copies.size(),
                     readback_is_write ? 1 : 0,
                     std::chrono::duration<double, std::milli>(now - wait_start).count(),
                     write_tick ? (long long)(tick_before - write_tick) : -1LL, write_done ? 1 : 0,
                     fast ? 1 : 0);
        if (!write_done && write_tick != 0) {
            // The GPU-written bindings this readback waited for (newest first).
            const u64 n = written_head.load();
            u32 shown = 0;
            for (u64 i = n; i-- > (n > written_bindings.size() ? n - written_bindings.size() : 0) &&
                            shown < 4;) {
                const WrittenBinding b = written_bindings[i % written_bindings.size()];
                bool overlaps = false;
                u64 cpu_lo = ~0ull, cpu_hi = 0;
                for (const auto& copy : copies) {
                    const u64 a = arena_base + copy.srcOffset;
                    overlaps |= b.address < a + copy.size && a < b.address + b.size;
                    cpu_lo = std::min(cpu_lo, a);
                    cpu_hi = std::max(cpu_hi, a + copy.size);
                }
                if (overlaps) {
                    std::fprintf(log->file,
                                 "# waited for GPU write %#llx+%llu (%lld ticks before), downloaded "
                                 "%#llx..%#llx\n",
                                 (unsigned long long)b.address, (unsigned long long)b.size,
                                 (long long)(tick_before - b.tick), (unsigned long long)cpu_lo,
                                 (unsigned long long)cpu_hi);
                    ++shown;
                }
            }
        }
        std::fflush(log->file);
    }
    memory_tracker->UnmarkRegionAsGpuModified(device_addr, size);
}

namespace {
// bbport: BB_BUFFER_STATS=1 — how buffer bindings reach the GPU, by guest region (256 MiB),
// printed every 5 s: small read-only copies into the stream buffer, arena bindings, and the
// bytes those re-upload after CPU writes. Input for engine-level short paths.
struct BufferStats {
    struct Region {
        u64 stream_count{}, stream_bytes{}, arena_count{}, arena_bytes{}, upload_bytes{};
    };
    std::map<u64, Region> regions;
    /// Hot window: frame of the last binding per 64 KiB block, and the distribution of the
    /// frames between uses (1, 2, 3, 4, 5-8, 9-16, 17+): the ring's reuse distance.
    std::unordered_map<u64, u64> last_use;
    std::array<u64, 7> reuse{};
    std::chrono::steady_clock::time_point window = std::chrono::steady_clock::now();
    u64 calls = 0;
};
/// 256 MiB regions; 1 MiB inside the hot 0x104xxxxxxx window (the engine's frame data).
BufferStats& Stats();
void NoteHotUse(VAddr address, u32 size) {
    if ((address >> 28) != 0x104) {
        return;
    }
    auto& st = Stats();
    const u64 frame = BbStats::gpu_frames.load(std::memory_order_relaxed);
    for (u64 block = address >> 16; block <= (address + size - 1) >> 16; ++block) {
        auto [it, inserted] = st.last_use.try_emplace(block, frame);
        if (!inserted && it->second != frame) {
            const u64 d = frame - it->second;
            ++st.reuse[d <= 4 ? d - 1 : d <= 8 ? 4 : d <= 16 ? 5 : 6];
            it->second = frame;
        }
    }
}
u64 RegionKey(VAddr address) {
    return (address >> 28) == 0x104 ? (address >> 20) | (1ull << 40) : address >> 28;
}
bool BufferStatsEnabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("BB_BUFFER_STATS");
        return value && value[0] == '1';
    }();
    return enabled;
}
BufferStats& Stats() {
    static BufferStats stats;
    return stats;
}
void PrintBufferStats() {
    auto& st = Stats();
    if ((++st.calls & 4095) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(now - st.window).count();
    if (seconds < 5.0) {
        return;
    }
    std::printf("Buffer stats (%.1f s, per second): region, stream copies/bytes, arena bindings, "
                "re-uploaded bytes\n", seconds);
    std::printf("  hot window reuse distance in frames (1,2,3,4,5-8,9-16,17+): %llu %llu %llu %llu "
                "%llu %llu %llu\n",
                (unsigned long long)st.reuse[0], (unsigned long long)st.reuse[1],
                (unsigned long long)st.reuse[2], (unsigned long long)st.reuse[3],
                (unsigned long long)st.reuse[4], (unsigned long long)st.reuse[5],
                (unsigned long long)st.reuse[6]);
    st.reuse = {};
    for (const auto& [region, r] : st.regions) {
        const u64 base = (region >> 40) ? (region & ((1ull << 40) - 1)) << 20 : region << 28;
        if ((region >> 40) && r.stream_bytes + r.upload_bytes < 1e6 * seconds) {
            continue; // quiet MiB of the hot window
        }
        std::printf("  %#012llx: %8.0f copies %8.2f MB, %8.0f arena %8.2f MB bound, %8.2f MB uploads\n",
                    static_cast<unsigned long long>(base), r.stream_count / seconds,
                    r.stream_bytes / seconds / 1e6, r.arena_count / seconds,
                    r.arena_bytes / seconds / 1e6,
                    r.upload_bytes / seconds / 1e6);
    }
    st.regions.clear();
    st.window = now;
}
} // namespace

std::pair<const Buffer*, u64> BufferCache::ObtainBuffer(VAddr device_addr, u32 size,
                                                        bool is_written, bool is_texel_buffer,
                                                        bool force_resident) {
    // Buffer-cache guards (upstream 0.8, from SrShadowy/bloodborne_pc d390bb2 by SrShadowy): a
    // zero-size binding would wrap device_addr + size - 1 and index the arena pages out of
    // bounds. Nothing is read or written; the stream buffer is the harmless empty binding.
    if (size == 0) {
        return {&stream_buffer, 0};
    }
    BB_SECTION(ObtainBuffer);
    // bbport BB_TEX_HOME: homed texture pages back before anything reads (or the GPU writes) them.
    BbTexHome::BeforeAccess(device_addr, size);
    const bool stats = BufferStatsEnabled();
    if (stats) {
        PrintBufferStats();
        NoteHotUse(device_addr, size);
    }
    // bbport BB_GUEST_IN_PLACE: buffers in the game's direct memory are used where they are. Small
    // read-only ones (constants) are still copied when bound (the stream path below): commands
    // decoded later (WriteData, constant RAM dumps) change them on the CPU in decode order, and
    // a draw decoded before must keep its values (buffer renaming). GPU writes are noted for
    // that: a range the GPU has yet to write is not copied.
    if (is_written && !shadows.empty()) {
        DropShadows(device_addr, size);
    }
    // bbport: a read-only binding of blocks that were resident and in place the last time, with
    // the residency unchanged since (most bindings in place, constants with
    // BB_CONSTANTS_IN_PLACE): the arena where it is, without the residency walk.
    struct InPlaceMemo {
        u64 first = ~0ULL, last = 0, generation = 0;
        const Buffer* arena = nullptr;
    };
    // bbport BB_LAYER_MEMORY: the game's memory in place through its chunk buffer (the module
    // says which); what is not whole in one chunk takes the paths below (VRAM copies).
    if (LayerMode() && (is_written || size > STREAM_THRESHOLD || ConstantsInPlace() ||
                        IsRegionGpuModified(device_addr, size) || LayerMirrored(device_addr, size))) {
        if (const auto bound = LayerBind(device_addr, size, is_written, is_texel_buffer)) {
            return *bound;
        }
        NoteLayerMiss(device_addr, size, is_written);
    }
    thread_local std::array<InPlaceMemo, 256> in_place_reads{};
    const u64 memo_first = device_addr >> block_shift;
    const u64 memo_last = (device_addr + size - 1) >> block_shift;
    auto& read_memo = in_place_reads[memo_first & (in_place_reads.size() - 1)];
    const bool memo_candidate = GuestInPlace() && !LayerMode() && !is_written &&
                                !is_texel_buffer && !stats &&
                                (size > STREAM_THRESHOLD || ConstantsInPlace());
    if (memo_candidate && maintained_epoch != packet_epoch) {
        Maintain(); // what EnsureResident does first: residency changes queued since
    }
    if (memo_candidate && read_memo.first == memo_first && read_memo.last == memo_last &&
        read_memo.generation == ResidencyGeneration()) {
        NoteUse(memo_first << block_shift, (memo_last - memo_first + 1) << block_shift);
        BbStats::bound_in_place_bytes.fetch_add(size, std::memory_order_relaxed);
        return {read_memo.arena, read_memo.arena->Offset(device_addr)};
    }
    if (GuestInPlace() && (is_written || size > STREAM_THRESHOLD || ConstantsInPlace() ||
                           IsRegionGpuModified(device_addr, size))) {
        const u64 first_block = device_addr >> block_shift;
        const u64 last_block = (device_addr + size - 1) >> block_shift;
        const auto* arena = GetArena(first_block, last_block);
        if (!arena) {
            // GetArena refused the span (d390bb2): keep the draw alive through the stream
            // buffer instead of dereferencing null.
            return {&stream_buffer, 0};
        }
        // GPU-written buffers: in place with write tracking (CPU reads of them stay coherent, as
        // before). Without it the GPU is a writer we hear of, like the loaders: VRAM wherever whole
        // blocks are known data, as a default heap. The CPU does not read what the GPU wrote there
        // (no readbacks: BB_READBACKS was relaxed before too); BB_GPU_WRITES_IN_PLACE=1 keeps them
        // in place (PCIe, ~9 ms a frame on an RX 7800 XT).
        static const bool writes_in_place_forced = [] {
            const char* env = std::getenv("BB_GPU_WRITES_IN_PLACE");
            return env && env[0] == '1';
        }();
        const bool writes_in_place = WriteTracking() || writes_in_place_forced || force_writes_in_place;
        if (is_written && !writes_in_place) {
            NoteGpuWrite(device_addr, size);
        }
        EnsureResident(arena, first_block, last_block, is_written && writes_in_place);
        if (MixStats()) {
            NoteResidencyMix(first_block, last_block, size, is_written);
        }
        if (is_written && size > 64_KB && BbStats::enabled) {
            NoteLargeGpuWrite(device_addr, size);
        }
        if (IsInPlace(device_addr, size)) {
            if (is_written) {
                WriteTicks().Note(device_addr, size, scheduler.CurrentTick());
            }
            BbStats::bound_in_place_bytes.fetch_add(size, std::memory_order_relaxed);
            if (is_written) {
                BbStats::bound_in_place_written_bytes.fetch_add(size, std::memory_order_relaxed);
            }
            if (is_texel_buffer && !is_written) {
                SynchronizeMemoryFromImage(arena, arena->Offset(device_addr), device_addr, size);
            }
            TraceBinding(device_addr, size, is_written, is_written ? 0 : 2);
            if (!is_written && !is_texel_buffer) {
                if (const auto shadow = ShadowCopy(device_addr, size)) {
                    return *shadow;
                }
            }
            if (memo_candidate) {
                read_memo = {memo_first, memo_last, ResidencyGeneration(), arena};
            }
            return {arena, arena->Offset(device_addr)};
        }
    }
    // bbport BB_UMA: a read-only binding the arena path would take (over the stream threshold, not
    // one that must be resident there) lying in one shared granule: that granule's own buffer.
    if (UmaActive() && !force_resident && size > STREAM_THRESHOLD) {
        if (const auto direct = UmaDirect(device_addr, size, is_written, is_texel_buffer)) {
            return *direct;
        }
    }
    // For read-only buffers use device local stream buffer to reduce renderpass breaks.
    if (!force_resident && !is_written && size <= STREAM_THRESHOLD &&
        !IsRegionGpuModified(device_addr, size)) {
        BB_SECTION(ObtainStream);
        if (stats) {
            auto& region = Stats().regions[RegionKey(device_addr)];
            ++region.stream_count;
            region.stream_bytes += size;
        }
        // bbport: the guest data is copied on a copy thread, started now; submission and
        // guest-visible fences wait for it (Scheduler::WaitHostCopies).
        if (!stream_buffer.mapped_data.empty() &&
            !BbToggle::Disabled(BbToggle::DeferredStreamCopies)) {
            if (const auto offset = stream_buffer.Reserve(size, instance.UniformMinAlignment())) {
                SmallGuestCopy({
                    .run = &RunGuestCopy,
                    .context = this,
                    .source = device_addr,
                    .destination = reinterpret_cast<u64>(stream_buffer.mapped_data.data() + *offset),
                    .size = size,
                    .extra = reinterpret_cast<u64>(static_cast<Buffer*>(&stream_buffer)),
                });
                TraceBinding(device_addr, size, false, 3);
                return {&stream_buffer, *offset};
            }
        }
        const auto [data, offset] = stream_buffer.Map(size, instance.UniformMinAlignment());
        memory->CopySparseMemory(device_addr, data, size);
        stream_buffer.Commit();
        TraceBinding(device_addr, size, false, 3);
        return {&stream_buffer, offset};
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    if (!arena) {
        return {&stream_buffer, 0}; // d390bb2: no arena for an impossible span
    }
    EnsureResident(arena, first_block, last_block);
    BB_SECTION(ObtainVram);
    if (!is_written) {
    }
    const u64 uploaded_before = BbStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    if (GuestInPlace()) {
        BbStats::bound_vram_bytes.fetch_add(size, std::memory_order_relaxed);
    }
    // bbport BB_UMA: GPU data is about to be noted over [device_addr, +size) (the only place copy
    // mode marks pages GPU-modified): in-place verdicts over armed blocks there are taken again.
    if (is_written && UmaActive() && BbUma::Dynamic::AnyArmed(device_addr, size)) {
        BbUma::NoteVerdictChange();
    }
    SynchronizeMemory(arena, device_addr, size, is_written, is_texel_buffer);
    if (stats) {
        auto& region = Stats().regions[RegionKey(device_addr)];
        ++region.arena_count;
        region.arena_bytes += size;
        region.upload_bytes +=
            BbStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
    }
    if (is_written) {
        gpu_modified_ranges.Add(device_addr, size);
        WriteTicks().Note(device_addr, size, scheduler.CurrentTick());
        if (Readbacks()) {
            written_bindings[written_head.fetch_add(1) % written_bindings.size()] =
                WrittenBinding{device_addr, size, scheduler.CurrentTick()};
        }
    }
    TraceBinding(device_addr, size, is_written, is_written ? 1 : 4);
    return {arena, arena->Offset(device_addr)};
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::CommandWriteMirror(VAddr device_addr,
                                                                           u32 size) {
    if (!LayerMode() || size == 0) {
        return std::nullopt;
    }
    const auto resolution = BbLayer::GpuMemory::Get().Resolve(device_addr, size);
    if (resolution.kind != BbLayer::Resolution::Kind::Mirror) {
        return std::nullopt;
    }
    // Not over volatile blocks (refreshed from the game's memory anyway) or data only the GPU has
    // there (copied back before a demotion; a write beside it keeps the rules simple).
    const u64 first = device_addr >> block_shift, end = ((device_addr + size - 1) >> block_shift) + 1;
    if (layer_volatile.Overlaps(first, end) || gpu_modified_ranges.Intersects(device_addr, size)) {
        return std::nullopt;
    }
    auto* mirror = static_cast<Buffer*>(resolution.span.source->owner);
    return std::pair<const Buffer*, u64>{mirror, mirror->Offset(device_addr)};
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::CommandWriteTarget(VAddr device_addr,
                                                                           u32 size) {
    if (!GuestInPlace() || size == 0) {
        return std::nullopt;
    }
    if (LayerMode()) {
        // Written by the GPU in place: a VRAM copy of it would be stale (step 3a), unless the
        // range is whole in one mirror: then the caller writes that copy too (CommandWriteMirror).
        // Demoting it made watched blocks (BB_LAYER_WATCH) go back and forth between VRAM and in
        // place (WRITE_DATA beside the data shaders read: 2 GiB a minute).
        if (!CommandWriteMirror(device_addr, size)) {
            LayerDemote(device_addr >> block_shift, ((device_addr + size - 1) >> block_shift) + 1,
                        true, 2);
        }
        const auto target = LayerInPlace(device_addr, size);
        if (target) {
            WriteTicks().Note(device_addr, size, scheduler.CurrentTick());
        }
        return target;
    }
    const u64 first_block = device_addr >> block_shift;
    const u64 last_block = (device_addr + size - 1) >> block_shift;
    const auto* arena = GetArena(first_block, last_block);
    if (!arena) {
        return std::nullopt; // d390bb2: no arena for an impossible span
    }
    EnsureResident(arena, first_block, last_block);
    if (!IsInPlace(device_addr, size)) {
        return std::nullopt;
    }
    WriteTicks().Note(device_addr, size, scheduler.CurrentTick());
    return std::pair<const Buffer*, u64>{arena, arena->Offset(device_addr)};
}

std::pair<const Buffer*, u64> BufferCache::ObtainBufferForImage(VAddr device_addr, u32 size) {
    // d390bb2: a zero-size image binding would wrap the range and index the arena pages out of
    // bounds; give it the empty stream binding.
    if (size == 0) {
        return {&stream_buffer, 0};
    }
    BbTexHome::BeforeAccess(device_addr, size); // bbport BB_TEX_HOME
    // bbport BB_GUEST_IN_PLACE: texture data is read by the GPU from the game's memory itself:
    // through the arena where it is bound in place, else (BB_CHUNK_TEXTURES) from its guest
    // memory chunk.
    if (LayerMode()) {
        // From its mirror where the data is in VRAM (the GPU may have written it there), else
        // in place (a mixed range: the GPU's data in mirrors copied back first, LayerBind). No
        // mirror is made for an upload: the image holds the data in VRAM.
        if (const auto source = LayerBind(device_addr, size, false, false, false)) {
            TraceBinding(device_addr, size, false, 6);
            return *source;
        }
        NoteLayerMiss(device_addr, size, false);
    } else if (GuestInPlace()) {
        // bbport BB_UMA: off (copy mode): a texture upload is a CPU snapshot at record time (below),
        // never a GPU read of shared memory the game may rewrite before the GPU gets there.
        const u64 first_block = device_addr >> block_shift;
        const u64 last_block = (device_addr + size - 1) >> block_shift;
        if (InPlaceTextures()) {
            EnsureResident(GetArena(first_block, last_block), first_block, last_block, true);
        }
        if (IsInPlace(device_addr, size)) {
            const auto* arena = GetArena(first_block, last_block);
            if (!arena) {
                return {&stream_buffer, 0}; // d390bb2: no arena for an impossible span
            }
            TraceBinding(device_addr, size, false, 5);
            return {arena, arena->Offset(device_addr)};
        }
        if (ChunkTextures() && !IsRegionGpuModified(device_addr, size)) {
            if (const auto source = GuestChunkSource(device_addr, size)) {
                TraceBinding(device_addr, size, false, 6);
                    return *source;
            }
        }
    }
    if (IsRegionGpuModified(device_addr, size)) {
        TraceBinding(device_addr, size, false, 7);
        return ObtainBuffer(device_addr, size, false);
    }
    // bbport: BB_PREUPLOAD — texture data comes from the arena (device-local): only the pages
    // the CPU changed since are uploaded into it, and the background pre-upload keeps it
    // current, so a streaming burst detiles from VRAM instead of copying everything through
    // the CPU and the PCIe bus in that frame.
    if (PreuploadEnabled()) {
        const u64 first_block = device_addr >> block_shift;
        const u64 last_block = (device_addr + size - 1) >> block_shift;
        // Mode 1 (no new VRAM): only where the arena already holds the range.
        bool resident = true;
        if (PreuploadMode() != 2) {
            resident_ranges.ForEachGap(first_block, last_block + 1,
                                       [&](u64, u64) { resident = false; });
        }
        if (const auto* arena = resident ? GetArena(first_block, last_block) : nullptr) {
            EnsureResident(arena, first_block, last_block);
            SynchronizeMemory(arena, device_addr, size, false, false);
            TraceBinding(device_addr, size, false, 8);
            return {arena, arena->Offset(device_addr)};
        }
    }
    TraceBinding(device_addr, size, false, 9);
    return ObtainSnapshot(device_addr, size);
}

std::pair<const Buffer*, u64> BufferCache::ObtainSnapshot(VAddr device_addr, u32 size) {
    BbTexHome::BeforeAccess(device_addr, size); // bbport BB_TEX_HOME: copied on the copy threads
    const auto staging = staging_pool.Request(size, VideoCore::MemoryType::HostUncached,
                                              instance.StorageMinAlignment());
    if (!BbToggle::Disabled(BbToggle::DeferredUploads)) {
        // bbport: texture data is copied on the copy threads (streaming: 100+ MB per frame);
        // the upload reads the staging only after submission, which waits for the copies.
        constexpr u64 Chunk = 1_MB;
        for (u64 offset = 0; offset < staging.size; offset += Chunk) {
            const BbCopy::Item item{
                .run = &RunGuestCopy,
                .context = this,
                .source = device_addr + offset,
                .destination = reinterpret_cast<u64>(staging.mapped + offset),
                .size = std::min(Chunk, staging.size - offset),
                .extra = reinterpret_cast<u64>(staging.buffer),
            };
            if (staging.size < Chunk) {
                SmallGuestCopy(item);
            } else {
                BbCopy::Async([item] { item.run(item); });
                scheduler.NoteHostCopySource(item.source, item.size);
            }
        }
        return {staging.buffer, staging.offset};
    }
    memory->CopySparseMemory(device_addr, staging.mapped, staging.size);
    staging.Flush();
    return {staging.buffer, staging.offset};
}

bool BufferCache::IsRegionCpuModified(VAddr addr, size_t size) {
    return memory_tracker->IsRegionCpuModified(addr, size);
}

bool BufferCache::IsRegionGpuModified(VAddr addr, size_t size) {
    if (memory_tracker->IsRegionGpuModified(addr, size)) {
        return true;
    }
    // bbport BB_GUEST_IN_PLACE: GPU writes are not tracked per page; one not done yet counts.
    // So does what the GPU wrote into a VRAM copy (NoteGpuWrite: its data, as a default heap):
    // the game's memory under it is older (issue #122). BB_GPU_DATA_CHECK=0: not counted.
    static const bool gpu_data_check = [] {
        const char* env = std::getenv("BB_GPU_DATA_CHECK");
        return !(env && env[0] == '0');
    }();
    if (gpu_data_check && GuestInPlace() && !LayerMode() && gpu_written_bytes.Overlaps(addr, addr + size) &&
        !IsInPlace(addr, size)) {
        return true;
    }
    if (GuestInPlace()) {
        const u64 tick = WriteTicks().Newest(addr, size);
        if (tick == 0 || scheduler.GetWorkSemaphore()->IsFree(tick)) {
            return false;
        }
        // Asking the driver is a system call, and the GPU command thread asks for thousands of
        // constant bindings a frame: at most every ~250 us per thread (until then the write
        // counts as not done, which only takes the slower, always correct path; the GPU signal
        // thread refreshes the known tick on every fence anyway).
        thread_local u64 last_refresh = 0;
        static const u64 refresh_cycles = BbCpu::MicrosToCycles(250);
        if (const u64 now = BbCpu::Cycles(); now - last_refresh > refresh_cycles) {
            last_refresh = now;
            scheduler.GetWorkSemaphore()->Refresh();
        }
        return !scheduler.GetWorkSemaphore()->IsFree(tick);
    }
    return false;
}

void BufferCache::ProcessFaultBuffer() {
    fault_manager->ProcessFaultBuffer();
}

void BufferCache::SynchronizeDmaBuffers() {
    // A shader of this submission reaches memory by address (the BDA page table): the copies
    // are not returned in it (ReturnQueuedCopies, CompactResidency).
    dma_tick = scheduler.CurrentTick();
    for (const auto& range : resident_ranges) {
        const u64 page = range.start >> (arena_page_bits - block_shift);
        const VAddr device_addr = range.start << block_shift;
        const u64 size = (range.end - range.start) << block_shift;
        SynchronizeMemory(address_space[page], device_addr, size, false, false);
    }
}

const Buffer* BufferCache::GetArena(u64 first_block, u64 last_block) {
    // Buffer-cache guards (upstream 0.8, from SrShadowy/bloodborne_pc d390bb2 by SrShadowy): a
    // malformed binding (a wrapped range, an address past the table, a span over more than two
    // arena pages) must not index address_space out of bounds or stop the game: logged
    // (rate-limited) and refused; the binding callers take the stream-buffer fallback.
    if (first_block > last_block) {
        return nullptr;
    }
    const u64 first_page = first_block >> blocks_per_arena_page_shift;
    const u64 last_page = last_block >> blocks_per_arena_page_shift;
    if (last_page >= num_arena_pages || last_page - first_page > 1) {
        static std::atomic<u64> reported{0};
        const u64 n = reported.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || n % 1024 == 0) {
            LOG_ERROR(Render, "GetArena: pages {}..{} ({} in the table), binding skipped",
                      first_page, last_page, num_arena_pages);
        }
        return nullptr;
    }

    const auto* first_arena = address_space[first_page];
    const auto* last_arena = address_space[last_page];
    if (first_arena == last_arena) {
        if (!first_arena) {
            const u64 base_block = Common::AlignDownPow2<u64>(first_block, blocks_per_arena_page);
            const u64 num_pages = last_page - first_page + 1;
            const auto* new_arena =
                &arenas.emplace_back(instance, base_block << block_shift,
                                     num_pages << arena_page_bits,
                                     non_sparse_arenas ? MemoryType::Backed : MemoryType::Sparse);
            address_space[first_page] = new_arena;
            address_space[last_page] = new_arena;
        }
        return address_space[first_page];
    }

    LOG_WARNING(Render, "Migrating arena");

    const u64 first_addr = first_arena ? first_arena->cpu_addr : (first_page << arena_page_bits);
    const u64 first_size = first_arena ? first_arena->size_bytes : arena_page_size;
    const u64 last_size = last_arena ? last_arena->size_bytes : arena_page_size;

    const u64 base_block = first_addr >> block_shift;
    const u64 total_size = first_size + last_size;
    // Arenas only grow by merging; one the driver may refuse cannot be made (a request this wide
    // needs a driver with larger sparse buffers; the game's bindings are far below a page).
    ASSERT_MSG(total_size <= max_arena_bytes,
               "Merged arena of {} MiB exceeds the {} MiB sparse buffers the driver takes",
               total_size >> 20, max_arena_bytes >> 20);
    const u64 end_block = (first_addr + total_size) >> block_shift;
    auto* new_arena = &arenas.emplace_back(instance, first_addr, total_size,
                                           non_sparse_arenas ? MemoryType::Backed
                                                             : MemoryType::Sparse);
    if (non_sparse_arenas) {
        MigrateBackedArenas(new_arena, base_block, end_block);
    } else {
        auto* bind = BindsForArena(new_arena);
        resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
            const u64 start = std::max(base_block, backing.start);
            const u64 end = std::min(end_block, backing.end);
            bind->binds.push_back(vk::SparseMemoryBind{
                .resourceOffset = (start - base_block) << block_shift,
                .size = (end - start) << block_shift,
                .memory = backing.memory,
                .memoryOffset = (backing.offset + (start - backing.start)) << block_shift,
            });
        });
    }

    u64 base_page = first_addr >> arena_page_bits;
    for (u32 page = 0; page < (first_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    base_page = last_page;
    for (u32 page = 0; page < (last_size >> arena_page_bits); ++page) {
        address_space[base_page + page] = new_arena;
    }
    return new_arena;
}

void BufferCache::MigrateBackedArenas(const Buffer* merged, u64 base_block, u64 end_block) {
    // The old arenas stay in `arenas` and keep their memory (it is not reclaimed): commands
    // recorded so far may still use them. Their blocks resident now are copied into the merged
    // arena, which every later binding uses.
    struct Moved {
        u64 start, end;
        const Buffer* source;
    };
    std::vector<Moved> moved;
    resident_ranges.ForEachInRange(base_block, end_block, [&](const Backing& backing) {
        const Buffer* source = nullptr;
        for (const auto& old : arenas) {
            if (&old != merged && old.BackingMemory() == backing.memory) {
                source = &old;
                break;
            }
        }
        ASSERT_MSG(source, "A resident block of a merged arena lies in no arena");
        moved.push_back({std::max(base_block, backing.start), std::min(end_block, backing.end),
                         source});
    });
    if (moved.empty()) {
        return;
    }
    BbStats::Timer timer{BbStats::t_resident};

    // One copy command per source arena (the GPU copies the blocks, stream order and barriers as
    // for any buffer copy), and the page table entries of the blocks rewritten to the new addresses.
    u64 total_blocks = 0;
    for (const auto& range : moved) {
        total_blocks += range.end - range.start;
    }
    boost::container::small_vector<vk::BufferCopy, 8> table_copies;
    const auto staging =
        staging_pool.Request(total_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 staging_offset = staging.offset;
    for (const auto& range : moved) {
        const u64 new_offset = (range.start << block_shift) - merged->cpu_addr;
        for (u64 block = range.start; block < range.end; ++block) {
            *(bda_addrs++) = merged->BufferDeviceAddress() + new_offset +
                             ((block - range.start) << block_shift);
        }
        const u64 table_size = (range.end - range.start) * sizeof(vk::DeviceAddress);
        table_copies.emplace_back(staging_offset, range.start * sizeof(vk::DeviceAddress),
                                  table_size);
        staging_offset += table_size;
    }
    std::vector<const Buffer*> sources;
    for (const auto& range : moved) {
        if (std::ranges::find(sources, range.source) == sources.end()) {
            sources.push_back(range.source);
        }
    }
    for (const Buffer* source : sources) {
        boost::container::small_vector<vk::BufferCopy, 8> copies;
        for (const auto& range : moved) {
            if (range.source == source) {
                copies.emplace_back((range.start << block_shift) - source->cpu_addr,
                                    (range.start << block_shift) - merged->cpu_addr,
                                    (range.end - range.start) << block_shift);
            }
        }
        runtime.CopyBuffer(source, merged, copies);
    }
    staging.Flush();
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), table_copies);

    // The data now in the merged arena was written there by the copy: a readback of GPU-written
    // blocks (the readback queue) waits for the tick that records it, not only for the older GPU
    // write.
    const u64 tick = scheduler.CurrentTick();
    for (const auto& range : moved) {
        gpu_modified_ranges.ForEachInRange(
            range.start << block_shift, (range.end - range.start) << block_shift,
            [&](VAddr start, VAddr end) { WriteTicks().Note(start, end - start, tick); });
    }
    for (const auto& range : moved) {
        Backing backing;
        backing.start = range.start;
        backing.end = range.end;
        backing.memory = merged->BackingMemory();
        backing.offset = ((range.start << block_shift) - merged->cpu_addr) >> block_shift;
        resident_ranges.Add(backing);
    }
}

void BufferCache::EnsureResident(const Buffer* arena, u64 first_block, u64 last_block,
                                 bool in_place) {
    if (!arena) {
        return; // d390bb2: GetArena refused the range; the binding takes the fallback
    }
    BB_SECTION(EnsureResident);
    NoteUse(first_block << block_shift, (last_block - first_block + 1) << block_shift);
    if (maintained_epoch != packet_epoch) {
        Maintain();
    }
    // bbport: the blocks were all resident the last time and nothing changed since: no interval
    // lookup (it ran for every buffer binding).
    thread_local std::array<ResidencyMemo, 256> resident_memo{};
    auto& memo = resident_memo[first_block & (resident_memo.size() - 1)];
    if (memo.first == first_block && memo.last == last_block &&
        memo.generation == ResidencyGeneration()) {
        return;
    }
    IntervalList bind_ranges;
    resident_ranges.ForEachGap(first_block, last_block + 1,
                               [&](u64 start, u64 end) { bind_ranges.Add({start, end}); });
    if (bind_ranges.Empty()) {
        memo = {first_block, last_block, ResidencyGeneration()};
        return;
    }
    BbStats::Timer timer{BbStats::t_resident};

    // bbport BB_GUEST_IN_PLACE: blocks of the game's direct memory are bound to the memory it
    // lives in; the rest (and everything without it) gets VRAM as before.
    std::vector<ResidentBind> binds;
    if (non_sparse_arenas) {
        // bbport: the arena owns its memory: a block is resident at its place in it, nothing is
        // allocated or bound (the page table entries and uploads below are the same).
        for (const auto& range : bind_ranges) {
            binds.push_back({range.start, range.end, arena->BackingMemory(),
                             (range.start << block_shift) - arena->cpu_addr});
        }
        bind_ranges.Clear();
    } else if (GuestInPlace()) {
        // bbport BB_UMA: not here (GuestInPlace() is false): every block gets VRAM below, exactly
        // as in copy mode; shared granules are never bound into the arena (UmaDirect).
        IntervalList rest;
        for (const auto& range : bind_ranges) {
            BindInPlace(range.start, range.end, binds, rest, in_place);
        }
        bind_ranges = std::move(rest);
    }
    u64 vram_blocks = 0;
    for (const auto& range : bind_ranges) {
        vram_blocks += range.end - range.start;
    }

    if (vram_blocks != 0) {
        // bbport: the slots of blocks that left VRAM first, block by block. A request of several
        // blocks only ever took new space, and the free slots piled up while new 64 MiB chunks
        // were allocated.
        IntervalList rest_ranges;
        for (const auto& range : bind_ranges) {
            u64 block = range.start;
            for (; block < range.end && free_slot_count != 0; ++block) {
                const auto [memory, memory_offset] = AllocateResidency(block_size);
                auto* last = binds.empty() ? nullptr : &binds.back();
                if (last && last->end == block && last->memory == memory &&
                    last->offset + ((block - last->start) << block_shift) == memory_offset) {
                    last->end = block + 1;
                } else {
                    binds.push_back({block, block + 1, memory, memory_offset});
                }
                --vram_blocks;
            }
            if (block < range.end) {
                rest_ranges.Add({block, range.end});
            }
        }
        if (vram_blocks != 0) {
            auto [memory, memory_offset] = AllocateResidency(vram_blocks << block_shift);
            for (const auto& range : rest_ranges) {
                binds.push_back({range.start, range.end, memory, memory_offset});
                memory_offset += (range.end - range.start) << block_shift;
            }
        }
    }

    u64 total_blocks = 0;
    for (const auto& bind : binds) {
        total_blocks += bind.end - bind.start;
    }
    boost::container::small_vector<vk::BufferCopy, 8> copies;
    const auto staging =
        staging_pool.Request(total_blocks * sizeof(vk::DeviceAddress), MemoryType::HostUncached);
    ArenaBinds* arena_binds = non_sparse_arenas ? nullptr : BindsForArena(arena);
    auto* bda_addrs = reinterpret_cast<vk::DeviceAddress*>(staging.mapped);
    u64 offset = staging.offset;
    for (const auto& bind : binds) {
        Backing backing;
        backing.start = bind.start;
        backing.end = bind.end;
        backing.memory = bind.memory;
        backing.offset = bind.offset >> block_shift;
        resident_ranges.Add(backing);
        if (CopyQueueActive() && residency_chunks.contains(static_cast<VkDeviceMemory>(bind.memory))) {
            QueueCopies(bind.start, bind.end);
        }
        // bbport BB_UMA: VRAM copies by binding class ("Arena by class" in the memory split).
        if (UmaActive() && residency_chunks.contains(static_cast<VkDeviceMemory>(bind.memory))) {
            for (u64 block = bind.start; block < bind.end; ++block) {
                NoteArenaResident(block);
            }
        }

        const u64 resource_offset = (bind.start << block_shift) - arena->cpu_addr;
        const u64 bind_size = (bind.end - bind.start) << block_shift;
        if (arena_binds) {
            arena_binds->binds.emplace_back(vk::SparseMemoryBind{
                .resourceOffset = resource_offset,
                .size = bind_size,
                .memory = bind.memory,
                .memoryOffset = bind.offset,
            });
        }
        for (u64 block = 0; block < bind_size; block += block_size) {
            *(bda_addrs++) = arena->BufferDeviceAddress() + resource_offset + block;
        }
        const u64 copy_size = (bind.end - bind.start) * sizeof(vk::DeviceAddress);
        copies.emplace_back(offset, bind.start * sizeof(vk::DeviceAddress), copy_size);
        offset += copy_size;
    }

    staging.Flush();
    for (const auto& copy : copies) {
        EnsureBdaTablePages(copy.dstOffset, copy.size);
    }
    runtime.CopyBuffer(staging.buffer, bda_pagetable_buffer.get(), copies);
}

std::pair<vk::DeviceMemory, u64> BufferCache::AllocateResidency(u64 bytes) {
    ASSERT_MSG(!non_sparse_arenas, "Residency memory requested for an arena that owns its memory");
    if (bytes == block_size && free_slot_count != 0) {
        // bbport: a slot of the fullest chunk: the emptier ones drain and go back to the driver.
        auto best = residency_chunks.end();
        for (auto it = residency_chunks.begin(); it != residency_chunks.end(); ++it) {
            if (!it->second.free_offsets.empty() &&
                (best == residency_chunks.end() || it->second.used > best->second.used)) {
                best = it;
            }
        }
        if (best != residency_chunks.end()) {
            const u64 offset = best->second.free_offsets.back();
            best->second.free_offsets.pop_back();
            best->second.used += block_size;
            --free_slot_count;
            NoteResidencyUnused();
            return {vk::DeviceMemory{best->first}, offset};
        }
    }
    // bbport: residency comes out of 64 MiB blocks (a larger request gets its own): a streaming
    // burst bound hundreds of small ranges, each its own vkAllocateMemory (~8 ms a burst). At most
    // one block is partly unused. The next block is allocated in the background once half of the
    // current one is used: the kernel clears new memory, on a Steam Deck with the CPU (16-22 ms a
    // burst). At most one spare block.
    constexpr u64 ResidencyBlock = 64_MB;
    // bbport: VRAM full (a 4 GB card: "ErrorOutOfDeviceMemory", the game stopped): the block
    // comes from system memory the GPU reads over the bus, as a PC game's data spills there.
    // Slower, not fatal. BB_RESIDENCY_VRAM_LIMIT_MB=N (tests): VRAM "full" after N MiB of blocks.
    const auto allocate = [this](u64 size) {
        static const u64 test_limit = [] {
            const char* env = std::getenv("BB_RESIDENCY_VRAM_LIMIT_MB");
            return env ? std::strtoull(env, nullptr, 10) << 20 : 0;
        }();
        static std::atomic<u64> vram_bytes{0};
        const auto device = instance.GetDevice();
        vk::Result result = vk::Result::eErrorOutOfDeviceMemory;
        vk::DeviceMemory memory{};
        // FixedArena: no VRAM in the arena (system memory, as the guest chunks it is bound with).
        if (FixedArena() && arena_fallback_type_index) {
            // bbport: out of memory here too returns none (the caller waits and tries again):
            // Vulkan::Check stopped the game (upstream bloodborne_pc #173, PR #206).
            auto host = device.allocateMemory(
                {.allocationSize = size, .memoryTypeIndex = *arena_fallback_type_index});
            if (host.result != vk::Result::eSuccess) {
                return vk::DeviceMemory{};
            }
            memory = host.value;
            BbStats::device_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
            BbStats::residency_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
            return memory;
        }
        if (!test_limit || vram_bytes.load(std::memory_order_relaxed) + size <= test_limit) {
            auto vram = device.allocateMemory({.allocationSize = size,
                                               .memoryTypeIndex = arena_memory_type_index});
            result = vram.result;
            memory = vram.value;
        }
        if (result == vk::Result::eSuccess) {
            vram_bytes.fetch_add(size, std::memory_order_relaxed);
        } else if ((result == vk::Result::eErrorOutOfDeviceMemory ||
                    result == vk::Result::eErrorOutOfHostMemory) &&
                   arena_fallback_type_index) {
            static std::atomic<bool> reported{false};
            if (!reported.exchange(true)) {
                std::printf("Guest memory: VRAM is full (%s): further copies of the game's memory "
                            "go to system memory (slower)\n",
                            vk::to_string(result).c_str());
            }
            auto host = device.allocateMemory(
                {.allocationSize = size, .memoryTypeIndex = *arena_fallback_type_index});
            if (host.result != vk::Result::eSuccess) {
                return vk::DeviceMemory{}; // as above
            }
            memory = host.value;
        } else {
            // No system-memory type for the arena (NVIDIA's sparse buffers take VRAM only):
            // AllocateResidency tries a smaller block and the other memory types.
            return vk::DeviceMemory{};
        }
        BbStats::device_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
        BbStats::residency_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
        return memory;
    };
    if (residency_used + bytes > residency_size) {
        u64 size = std::max(bytes, ResidencyBlock);
        vk::DeviceMemory memory =
            size == ResidencyBlock && spare_residency.valid() ? spare_residency.get() : vk::DeviceMemory{};
        // bbport: VRAM full and no system memory to spill to (NVIDIA's sparse buffers take VRAM
        // only; RTX 3050 4 GB: "Failed to allocate 64 MiB for guest memory copies", the game
        // stopped): the texture collector evicts by submissions again for a while, and this
        // request gets just its size, then any other memory type the arena can be bound to.
        if (!memory) {
            memory = allocate(size);
        }
        if (!memory) {
            VramPressure::NoteOutOfMemory();
            static std::atomic<u32> told{0};
            if (told.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::printf("Guest memory: VRAM is full (%llu MiB wanted): textures go sooner\n",
                            (unsigned long long)(size >> 20));
            }
            size = bytes;
            memory = allocate(size);
        }
        // Just the request's size, then any other memory type the arena can be bound to.
        const auto other_types = [&] {
            const auto& types = instance.GetMemoryProperties();
            vk::DeviceMemory any{};
            for (u32 i = 0; !any && i < types.memoryTypeCount; ++i) {
                if (((arena_memory_type_bits >> i) & 1) && i != arena_memory_type_index) {
                    auto other = instance.GetDevice().allocateMemory({.allocationSize = size, .memoryTypeIndex = i});
                    if (other.result == vk::Result::eSuccess) {
                        any = other.value;
                        BbStats::device_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
                        BbStats::residency_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
                    }
                }
            }
            return any;
        };
        if (!memory) {
            memory = other_types();
        }
        if (!memory) {
            // bbport: still full (upstream bloodborne_pc #163, #173, PR #206): the images the
            // collector evicted are destroyed only once the GPU is past them (deferred deletion),
            // so their memory was still taken. Wait for the submitted work (not the one being
            // recorded), run those deletions, try again before giving up.
            scheduler.ReclaimFinished();
            memory = allocate(size);
            if (!memory) {
                memory = other_types();
            }
            static std::atomic<u32> waited{0};
            if (memory && waited.fetch_add(1, std::memory_order_relaxed) < 8) {
                std::printf("Guest memory: memory was full: waited for the GPU to free evicted "
                            "textures (%llu MiB)\n",
                            (unsigned long long)(size >> 20));
            }
        }
        ASSERT_MSG(memory, "Failed to allocate {} MiB for guest memory copies: VRAM is full", size >> 20);
        residency_memory = memory;
        residency_size = size;
        residency_used = 0;
        residency_chunks[static_cast<VkDeviceMemory>(residency_memory)] = {size, 0, 0, 0};
    }
    const u64 offset = residency_used;
    residency_used += bytes;
    residency_chunks[static_cast<VkDeviceMemory>(residency_memory)].used += bytes;
    // bbport: nothing taken ahead of need while memory is short.
    if (!spare_residency.valid() && residency_used * 2 >= residency_size &&
        !VramPressure::RecentlyExhausted()) {
        spare_residency = std::async(std::launch::async, allocate, ResidencyBlock);
    }
    NoteResidencyUnused();
    return {residency_memory, offset};
}

void BufferCache::NoteResidencyUnused() {
    const u64 unused = free_slot_count * block_size + (residency_size - residency_used) +
                       (spare_residency.valid() ? 64_MB : 0);
    BbStats::residency_unused_bytes.store(unused, std::memory_order_relaxed);
    BbStats::residency_chunk_count.store(residency_chunks.size(), std::memory_order_relaxed);
}

u32 BufferCache::VramIdleSeconds() {
    static const u32 seconds = [] {
        const char* env = std::getenv("BB_VRAM_IDLE_SECONDS");
        return env ? u32(std::strtoul(env, nullptr, 10)) : 60u;
    }();
    return seconds;
}

void BufferCache::NoteResidencyMix(u64 first_block, u64 last_block, u64 size, bool is_written) {
    // Per class (0 in place, 1 VRAM, 2 mixed): bindings and bytes; mixed by read/write too.
    static std::array<std::atomic<u64>, 3> count{}, bytes{};
    static std::atomic<u64> mixed_written{0}, mixed_gpu_data{0};
    static std::atomic<u32> printed_second{0};
    u64 in_place = 0;
    in_place_blocks.ForEachInRange(first_block, last_block + 1, [&](const Interval& iv) {
        in_place += std::min(iv.end, last_block + 1) - std::max(iv.start, first_block);
    });
    const u64 blocks = last_block - first_block + 1;
    const int cls = in_place == blocks ? 0 : in_place == 0 ? 1 : 2;
    count[cls].fetch_add(1, std::memory_order_relaxed);
    bytes[cls].fetch_add(size, std::memory_order_relaxed);
    if (cls == 2) {
        if (is_written) {
            mixed_written.fetch_add(1, std::memory_order_relaxed);
        }
        if (gpu_modified_ranges.Intersects(first_block << block_shift, blocks << block_shift)) {
            mixed_gpu_data.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // Segment sizes for VRAM mirrors aligned to guest addresses (MEMORY_MODULE_PLAN): bindings
    // all in VRAM (and under 64 MiB) that cross a segment of 2^k MiB.
    constexpr std::array<u32, 6> SegmentMiB = {2, 4, 8, 16, 32, 64};
    static std::array<std::atomic<u64>, 6> crossing{};
    static std::atomic<u64> vram_small{0};
    const VAddr address = first_block << block_shift;
    if (cls == 1 && size < 64_MB) {
        vram_small.fetch_add(1, std::memory_order_relaxed);
        for (size_t i = 0; i < SegmentMiB.size(); ++i) {
            const u64 seg = u64(SegmentMiB[i]) << 20;
            if (address / seg != (address + size - 1) / seg) {
                crossing[i].fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (now - printed_second.load(std::memory_order_relaxed) >= 2) {
        printed_second.store(now, std::memory_order_relaxed);
        const auto take = [](std::atomic<u64>& v) { return (unsigned long long)v.exchange(0); };
        std::string cross_text;
        for (size_t i = 0; i < SegmentMiB.size(); ++i) {
            cross_text += fmt::format(" {}M:{}", SegmentMiB[i], take(crossing[i]));
        }
        // Distinct segments holding VRAM blocks now (VRAM a mirror of segments would take).
        std::string seg_text;
        for (const u32 mib : SegmentMiB) {
            const u64 seg_blocks = (u64(mib) << 20) >> block_shift;
            u64 segments = 0, last = ~0ULL;
            for (const auto& range : resident_ranges) {
                if (!residency_chunks.contains(static_cast<VkDeviceMemory>(range.memory))) {
                    continue;
                }
                for (u64 s = range.start / seg_blocks; s <= (range.end - 1) / seg_blocks; ++s) {
                    segments += s != last;
                    last = s;
                }
            }
            seg_text += fmt::format(" {}M:{}MiB", mib, segments * mib);
        }
        std::printf("Residency mix: VRAM bindings under 64 MiB %llu, crossing a segment of%s; "
                    "VRAM as segments of%s\n",
                    take(vram_small), cross_text.c_str(), seg_text.c_str());
        const auto c0 = take(count[0]), c1 = take(count[1]), c2 = take(count[2]);
        const auto b0 = take(bytes[0]) >> 20, b1 = take(bytes[1]) >> 20, b2 = take(bytes[2]) >> 20;
        std::printf("Residency mix (2 s): in place %llu bindings %llu MiB, VRAM %llu / %llu MiB, "
                    "mixed %llu / %llu MiB (%llu written, %llu over GPU-written data)\n",
                    c0, b0, c1, b1, c2, b2, take(mixed_written), take(mixed_gpu_data));
    }
}

void BufferCache::NoteUse(VAddr address, u64 size) {
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    const u32 tick = static_cast<u32>(scheduler.CurrentTick());
    const u64 last = std::min<u64>((address + size - 1) >> USE_GROUP_BITS, group_use.size() - 1);
    for (u64 group = address >> USE_GROUP_BITS; group <= last; ++group) {
        if (group_use[group] != now) {
            group_use[group] = now;
        }
        group_tick[group] = tick;
        if (group_demoted[group]) [[unlikely]] {
            group_demoted[group] = 0;
            const u64 first = (group << USE_GROUP_BITS) >> block_shift;
            const u64 end = ((group + 1) << USE_GROUP_BITS) >> block_shift;
            idle_demoted.ForEachInRange(first, end, [&](const Interval& range) {
                promote_candidates.Add({std::max(first, range.start), std::min(end, range.end)});
            });
            idle_demoted.Subtract(first, end);
        }
    }
}

void BufferCache::ReleaseResidencySlot(vk::DeviceMemory memory, u64 offset) {
    if (const auto it = residency_chunks.find(static_cast<VkDeviceMemory>(memory));
        it != residency_chunks.end()) {
        it->second.free_offsets.push_back(offset);
        ++free_slot_count;
        it->second.used -= block_size;
        if (it->second.used == 0) {
            it->second.empty_second = BbStats::coarse_second.load(std::memory_order_relaxed);
            it->second.empty_tick = scheduler.CurrentTick();
        }
    }
    NoteResidencyUnused();
}

vk::DeviceMemory BufferCache::SpareBindMemory() {
    if (!evicted_memory) {
        auto spare = instance.GetDevice().allocateMemory(
            {.allocationSize = block_size, .memoryTypeIndex = arena_memory_type_index});
        if (spare.result != vk::Result::eSuccess) {
            return {};
        }
        evicted_memory = spare.value;
        BbStats::device_alloc_bytes.fetch_add(block_size, std::memory_order_relaxed);
    }
    return evicted_memory;
}

bool BufferCache::EvictVramBlock(u64 block, bool idle) {
    if (non_sparse_arenas) {
        return false; // an arena's memory is its own: no block leaves it
    }
    const auto old = resident_ranges.Find(block);
    if (old == resident_ranges.end() || in_place_blocks.Contains(block) ||
        !residency_chunks.contains(static_cast<VkDeviceMemory>(old->memory))) {
        return false;
    }
    const vk::DeviceMemory memory = old->memory;
    const u64 offset = (old->offset + (block - old->start)) << block_shift;
    const VAddr address = block << block_shift;
    // bbport BB_VRAM_COPY_QUEUE: the block is bound to a block of spare memory instead of being
    // unbound (without the switch: unbound, as in 0.9.4). Unbinding
    // (memory = null) on Adreno's KGSL kernel driver unbinds every whole range the block lies in
    // (kgsl_vbo.c, kgsl_memdesc_remove_range with no child: it does not split a range, binding
    // does): the cache binds runs of blocks as one range, so the neighbours of a returned block
    // read the zero page while the cache thinks they are bound. On a Poco F7 Pro (Adreno 750) 5
    // idle blocks returned at boot lost the device when the save loaded. Any driver: the block's
    // slot is free all the same, and nothing that may still read the block faults.
    vk::DeviceMemory bind_memory{};
    if (CopyQueueEnabled()) {
        bind_memory = SpareBindMemory();
        if (!bind_memory) {
            return false; // stays in VRAM
        }
    }
    for (const auto& arena : arenas) {
        if (arena.cpu_addr <= address && address - arena.cpu_addr < arena.size_bytes) {
            BindsForArena(&arena)->binds.emplace_back(vk::SparseMemoryBind{
                .resourceOffset = address - arena.cpu_addr,
                .size = block_size,
                .memory = bind_memory,
                .memoryOffset = 0,
            });
        }
    }
    resident_ranges.Subtract(block, block + 1);
    NoteArenaReleased(block); // bbport BB_UMA
    memory_tracker->UnmarkRegionAsGpuModified(address, block_size);
    gpu_modified_ranges.Subtract(address, block_size);
    memory_tracker->MarkRegionAsCpuModified(address, block_size);
    ReleaseResidencySlot(memory, offset);
    // After the work submitted so far: it may still read the block.
    bind_wait_tick = std::max(bind_wait_tick, scheduler.CurrentTick() - 1);
    (idle ? BbStats::vram_idle_bytes : BbStats::vram_unmapped_bytes)
        .fetch_add(block_size, std::memory_order_relaxed);
    return true;
}

bool BufferCache::CopyHasGpuData(u64 block) {
    const VAddr address = block << block_shift;
    return IsRegionGpuModified(address, block_size) ||
           gpu_modified_ranges.Intersects(address, block_size);
}

bool BufferCache::BoundRecently(u64 block) const {
    // The current submission or the one before (not under it by more than 1; u32 wraps alike).
    return static_cast<u32>(scheduler.CurrentTick()) -
               group_tick[(block << block_shift) >> USE_GROUP_BITS] <=
           1;
}

bool BufferCache::RecentCopy(u64 block, u32 now) const {
    // CompactResidency gives back whole chunks, idle or not: not copies used in the last 2 s
    // (PR #37's margin) either.
    return BoundRecently(block) ||
           now - group_use[(block << block_shift) >> USE_GROUP_BITS] < 2;
}

bool BufferCache::CopyQueueEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_VRAM_COPY_QUEUE");
        return env && env[0] == '1';
    }();
    return on;
}

bool BufferCache::CopyQueueActive() const {
    // bbport BB_UMA: copy mode (GuestInPlace() is false): its VRAM copies are queued and returned as
    // there (shared granules are never in the arena).
    return CopyQueueEnabled() && !GuestInPlace() && !non_sparse_arenas && !copy_fifo_seq.empty();
}

u64 BufferCache::CopyCapBytes() {
    // BB_VRAM_COPY_CAP_MB: the VRAM copies the FIFO keeps (default 1024; at least 128).
    static const u64 cap = [] {
        const char* env = std::getenv("BB_VRAM_COPY_CAP_MB");
        const u64 mib = env && env[0] ? std::strtoull(env, nullptr, 10) : 0;
        return std::max<u64>(mib ? mib : 1024, 128) << 20;
    }();
    return cap;
}

bool BufferCache::HasVramCopy(u64 block) const {
    const auto old = resident_ranges.Find(block);
    return old != resident_ranges.end() && !in_place_blocks.Contains(block) &&
           residency_chunks.contains(static_cast<VkDeviceMemory>(old->memory));
}

u64 BufferCache::CopyBytes() const {
    u64 bytes = 0;
    for (const auto& [memory, chunk] : residency_chunks) {
        bytes += chunk.used;
    }
    return bytes;
}

void BufferCache::QueueCopies(u64 first_block, u64 end_block) {
    for (u64 block = first_block; block < end_block && block < copy_fifo_seq.size(); ++block) {
        if (++copy_fifo_next == 0) {
            ++copy_fifo_next; // 0 is "not queued"
        }
        copy_fifo_seq[block] = copy_fifo_next;
        copy_fifo.push_back({block, copy_fifo_next});
    }
}

u64 BufferCache::ReturnCopies(std::span<const u64> blocks) {
    // Their entries in the BDA page table go back to 0: a shader that reaches them through a
    // pointer faults (FaultManager) and the block is bound and uploaded again, as the first time.
    // A run of blocks is one fill.
    u64 run_start = 0, run_end = 0, returned = 0;
    const auto clear_run = [&] {
        if (run_end != run_start) {
            runtime.FillBuffer(bda_pagetable_buffer.get(), run_start * sizeof(vk::DeviceAddress),
                               (run_end - run_start) * sizeof(vk::DeviceAddress), 0u);
        }
    };
    for (const u64 block : blocks) {
        if (!EvictVramBlock(block, true)) {
            continue;
        }
        ++returned;
        if (block != run_end) {
            clear_run();
            run_start = block;
        }
        run_end = block + 1;
    }
    clear_run();
    return returned;
}

void BufferCache::ReturnQueuedCopies(u32 now) {
    // BB_VRAM_COPY_QUEUE: the copies are in a FIFO in the order they were made. Over the cap
    // (BB_VRAM_COPY_CAP_MB) the queue is walked from the front, oldest first, and the copies not
    // bound for BB_VRAM_IDLE_SECONDS (the idle test of group_use) are returned, down to 10%
    // under the cap, at most 128 MiB a second. A copy that is not idle, or was bound in this
    // submission or the one before, or holds data only the GPU has (it cannot be uploaded
    // again), is not returned and goes to the back of the queue (a second chance), so the walk
    // does not meet it again at once; one walk looks at no more entries than the queue holds
    // (8192 at most). Being used again does not move a copy by itself. If nothing is idle the
    // copies stay over the cap. Once per submission, and none in one that recorded a pointer
    // access (SynchronizeDmaBuffers): a block read through its page table entry by work recorded
    // before this point would be read from the spare memory once the rebinds ran, ahead of it.
    const u64 tick = scheduler.CurrentTick();
    if (tick == copy_fifo_scan_tick) {
        return;
    }
    copy_fifo_scan_tick = tick;
    const u32 idle_seconds = VramIdleSeconds(); // 0: no idle test (the oldest go whatever their use)
    if (!copy_fifo_logged) {
        copy_fifo_logged = true;
        std::printf("VRAM copies: FIFO queue, cap %llu MiB, idle >= %u s\n",
                    (unsigned long long)(CopyCapBytes() >> 20), idle_seconds);
        std::fflush(stdout);
        BbStats::vram_copy_queue.store(1, std::memory_order_relaxed);
    }
    if (dma_tick == tick) {
        return;
    }
    const u64 bytes = CopyBytes();
    BbStats::vram_copy_bytes.store(bytes, std::memory_order_relaxed);
    BbStats::vram_copy_queue_length.store(copy_fifo.size(), std::memory_order_relaxed);
    const u64 cap = CopyCapBytes(), low = cap - cap / 10;
    if (bytes > cap) {
        copy_fifo_draining = true;
    } else if (bytes <= low) {
        copy_fifo_draining = false;
    }
    if (!copy_fifo_draining || copy_fifo.empty() || copy_fifo_miss_second == now) {
        return;
    }
    if (copy_budget_second != now) {
        copy_budget_second = now;
        copy_budget_blocks = std::max<u64>(1, 128_MB >> block_shift);
    }
    if (copy_budget_blocks == 0) {
        return;
    }
    const u64 wanted = std::min<u64>(copy_budget_blocks, (bytes - low + block_size - 1) >> block_shift);
    std::vector<u64> take;
    std::vector<CopyEntry> second_chance;
    const size_t limit = std::min<size_t>(copy_fifo.size(), 8192);
    size_t scanned = 0;
    for (; scanned < limit && take.size() < wanted; ++scanned) {
        const CopyEntry entry = copy_fifo[scanned];
        if (copy_fifo_seq[entry.block] != entry.seq || !HasVramCopy(entry.block)) {
            continue; // stale: bound again since (a newer entry), or gone another way
        }
        const bool idle = idle_seconds == 0 ||
                          now - group_use[(entry.block << block_shift) >> USE_GROUP_BITS] >=
                              idle_seconds;
        if (!idle || BoundRecently(entry.block) || CopyHasGpuData(entry.block)) {
            second_chance.push_back(entry);
            continue;
        }
        copy_fifo_seq[entry.block] = 0;
        take.push_back(entry.block);
    }
    copy_fifo.erase(copy_fifo.begin(), copy_fifo.begin() + scanned);
    for (CopyEntry& entry : second_chance) {
        // Back of the queue, as a new entry (the old one was removed with the others scanned).
        if (++copy_fifo_next == 0) {
            ++copy_fifo_next;
        }
        entry.seq = copy_fifo_next;
        copy_fifo_seq[entry.block] = entry.seq;
        copy_fifo.push_back(entry);
    }
    if (take.empty()) {
        // Nothing to return: not looked for again in this second.
        copy_fifo_miss_second = now;
        if (now - copy_fifo_over_log_second >= 10) {
            copy_fifo_over_log_second = now;
            std::printf("VRAM copies over cap (%llu of %llu MiB), nothing idle for %u s\n",
                        (unsigned long long)(bytes >> 20), (unsigned long long)(cap >> 20),
                        idle_seconds);
            std::fflush(stdout);
        }
    } else {
        std::sort(take.begin(), take.end()); // runs of blocks: one page table fill each
        const u64 returned = ReturnCopies(take);
        copy_budget_blocks -= std::min<u64>(copy_budget_blocks, take.size());
        copy_returned_total += returned;
        BbStats::vram_copies_returned.fetch_add(returned, std::memory_order_relaxed);
        for (const u64 block : take) {
            if (HasVramCopy(block)) {
                QueueCopies(block, block + 1); // could not go (no spare memory): back of the queue
            }
        }
        const u64 now_bytes = CopyBytes();
        BbStats::vram_copy_bytes.store(now_bytes, std::memory_order_relaxed);
        std::printf("Guest memory: %llu VRAM copies returned (FIFO), %llu MiB in use\n",
                    (unsigned long long)returned, (unsigned long long)(now_bytes >> 20));
        std::fflush(stdout);
    }
    // Entries of copies that left another way pile up: drop them now and then.
    if (copy_fifo.size() > 4 * (CopyBytes() >> block_shift) + 4096) {
        std::deque<CopyEntry> live;
        for (const CopyEntry& entry : copy_fifo) {
            if (copy_fifo_seq[entry.block] == entry.seq && HasVramCopy(entry.block)) {
                live.push_back(entry);
            }
        }
        copy_fifo = std::move(live);
    }
    BbStats::vram_copy_queue_length.store(copy_fifo.size(), std::memory_order_relaxed);
}

void BufferCache::CompactResidency(u32 now) {
    // Returned copies leave free slots spread over every chunk: 210 MiB of them in 11 chunks after
    // 15 minutes of Central Yharnam, none empty, so none went back to the driver. With over
    // 128 MiB of free slots, every 10 s, the emptiest chunk the free slots of the others can take,
    // whose copies all hold no data only the GPU has and were all last bound 2 s ago or more,
    // gives them all back: bound again, they are uploaded again into fuller chunks
    // (AllocateResidency), and the empty chunk is freed (FreeEmptyResidencyChunks).
    // Not copies bound in this submission or the one before (BoundRecently): the draw pipe binds
    // a packet's buffers (BindResources, stage A) ahead of recording it (stage B), possibly in
    // the submission before, so "not bound in this submission" did not mean "not about to be
    // read". A Poco F7 Pro lost the device when an indirect dispatch read its arguments from a
    // copy returned that way (the spare memory: 1043118191x1064429451x1046607728 groups). None in
    // a submission that recorded a pointer access either (ReturnQueuedCopies).
    if (free_slot_count * block_size < 128_MB || now - last_evacuation < 10 ||
        dma_tick == scheduler.CurrentTick()) {
        return;
    }
    struct Count {
        u64 blocks = 0;
        bool gpu_data = false;
        bool recent = false;
    };
    std::unordered_map<VkDeviceMemory, Count> counts;
    for (const auto& range : resident_ranges) {
        const auto memory = static_cast<VkDeviceMemory>(range.memory);
        if (!residency_chunks.contains(memory)) {
            continue;
        }
        Count& count = counts[memory];
        count.blocks += range.end - range.start;
        for (u64 block = range.start;
             block < range.end && !count.gpu_data && !count.recent; ++block) {
            count.recent = RecentCopy(block, now);
            count.gpu_data = !count.recent && CopyHasGpuData(block);
        }
    }
    last_evacuation = now;
    auto emptiest = counts.end();
    for (auto it = counts.begin(); it != counts.end(); ++it) {
        const auto chunk = residency_chunks.find(it->first);
        if (it->first == static_cast<VkDeviceMemory>(residency_memory) || it->second.gpu_data ||
            it->second.recent || it->second.blocks == 0 ||
            it->second.blocks > free_slot_count - chunk->second.free_offsets.size()) {
            continue;
        }
        if (emptiest == counts.end() || it->second.blocks < emptiest->second.blocks) {
            emptiest = it;
        }
    }
    if (emptiest == counts.end()) {
        return;
    }
    std::vector<u64> blocks;
    u64 left = 0;
    for (const auto& range : resident_ranges) {
        if (static_cast<VkDeviceMemory>(range.memory) != emptiest->first) {
            continue;
        }
        for (u64 block = range.start; block < range.end; ++block) {
            if (RecentCopy(block, now)) {
                ++left;
            } else {
                blocks.push_back(block);
            }
        }
    }
    const u64 returned = ReturnCopies(blocks);
    copy_returned_total += returned;
    BbStats::vram_copies_returned.fetch_add(returned, std::memory_order_relaxed);
    residency_chunks[emptiest->first].evacuated_second = now;
    BbStats::evacuations.fetch_add(1, std::memory_order_relaxed);
    std::printf("Guest memory: a VRAM chunk emptied for the driver: %llu copies returned "
                "(%llu KiB), %llu bound since stay, %llu chunks\n",
                (unsigned long long)returned, (unsigned long long)((returned << block_shift) >> 10),
                (unsigned long long)left, (unsigned long long)residency_chunks.size());
    std::fflush(stdout);
}

void BufferCache::ProcessIdleBlocks() {
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    // bbport arena repack (BB_ARENA_REPACK; on with BB_UMA): half-empty residency chunks emptied by
    // moving their copies, once a second; the chunks it empties are freed below.
    RepackResidency(now);
    if (!CopyQueueActive() && !GuestInPlace() && !non_sparse_arenas && RepackEnabled() &&
        now != idle_scan_second) {
        idle_scan_second = now;
        FreeEmptyResidencyChunks(now);
    }
    if (CopyQueueActive()) {
        // bbport BB_VRAM_COPY_QUEUE: copies of the game's memory (BB_GUEST_IN_PLACE=0, the
        // phones) are returned oldest first over the cap, when idle for BB_VRAM_IDLE_SECONDS
        // (ReturnQueuedCopies), the chunks compacted, and emptied chunks freed.
        // Without the switch they were never returned (0.9.4): the chunks grew to the VRAM
        // limit while the world was walked (2 GiB in 8 minutes of Central Yharnam on a 12 GB
        // phone, where VRAM is the system's RAM) and Android swapped the game out.
        if (const u64 tick = scheduler.CurrentTick(); tick != compact_scan_tick) {
            compact_scan_tick = tick;
            CompactResidency(now);
        }
        ReturnQueuedCopies(now);
        if (now != idle_scan_second) {
            idle_scan_second = now;
            FreeEmptyResidencyChunks(now);
        }
        return;
    }
    // The layer's maintenance (write traps, retired mirrors, its statistics) has no sparse
    // binding in it: it runs with arenas that own their memory too (unified memory).
    if (!GuestInPlace() || VramIdleSeconds() == 0 || (non_sparse_arenas && !LayerMode())) {
        return;
    }
    if (now == idle_scan_second) {
        return;
    }
    idle_scan_second = now;
    if (LayerMode()) {
        LayerMaintain();
        LayerProcessIdle();
        return;
    }
    // Blocks in VRAM whose 2 MiB were not bound for the idle time go back in place
    // (ProcessDemotions: only blocks of the game's direct memory without GPU-written data).
    const u64 tick = scheduler.CurrentTick();
    for (const auto& range : resident_ranges) {
        if (!residency_chunks.contains(static_cast<VkDeviceMemory>(range.memory))) {
            continue; // in place
        }
        for (u64 block = range.start; block < range.end; ++block) {
            if (now - group_use[(block << block_shift) >> USE_GROUP_BITS] >= VramIdleSeconds()) {
                demotions_waiting.push_back({block, tick, false, true});
            }
        }
    }
    // Over 128 MiB of free slots: the blocks of the emptiest chunk go back in place too, idle or
    // not, when the free slots of the others can take them; the ones bound again return to VRAM
    // into fuller chunks (AllocateResidency), and the chunk empties. Free slots spread evenly
    // (half of 1.3 GiB) left no chunk empty. One chunk every 10 s, each once a minute at most
    // (blocks with GPU-written data stay).
    if (free_slot_count * block_size >= 128_MB && now - last_evacuation >= 10) {
        auto sparsest = residency_chunks.end();
        for (auto it = residency_chunks.begin(); it != residency_chunks.end(); ++it) {
            const ResidencyChunk& chunk = it->second;
            if (it->first == static_cast<VkDeviceMemory>(residency_memory) || chunk.used == 0 ||
                now - chunk.evacuated_second < 60) {
                continue;
            }
            if (sparsest == residency_chunks.end() || chunk.used < sparsest->second.used) {
                sparsest = it;
            }
        }
        const u64 free_elsewhere =
            sparsest == residency_chunks.end()
                ? 0
                : (free_slot_count - sparsest->second.free_offsets.size()) * block_size;
        if (sparsest != residency_chunks.end() && sparsest->second.used <= free_elsewhere) {
            sparsest->second.evacuated_second = now;
            last_evacuation = now;
            BbStats::evacuations.fetch_add(1, std::memory_order_relaxed);
            for (const auto& range : resident_ranges) {
                if (static_cast<VkDeviceMemory>(range.memory) != sparsest->first) {
                    continue;
                }
                for (u64 block = range.start; block < range.end; ++block) {
                    demotions_waiting.push_back({block, tick, false, true, true});
                }
            }
        }
    }
    FreeEmptyResidencyChunks(now);
}

void BufferCache::FreeEmptyResidencyChunks(u32 now) {
    // Chunks without blocks for 5 s, the rebinds away from them long done: back to the driver.
    // The rebinds went with the submission recorded when the chunk emptied (empty_tick), before
    // the next one; that one done, they are. (Waiting for no pending binds at all as well kept
    // every chunk: in copy mode nearly every submission binds something. Without
    // BB_VRAM_COPY_QUEUE it still waits for them, as in 0.9.4.)
    for (auto it = residency_chunks.begin(); it != residency_chunks.end();) {
        const ResidencyChunk& chunk = it->second;
        const VkDeviceMemory memory = it->first;
        if (chunk.used != 0 || memory == static_cast<VkDeviceMemory>(residency_memory) ||
            now - chunk.empty_second < 5 ||
            (!CopyQueueActive() && !pending_binds.empty()) ||
            !scheduler.GetWorkSemaphore()->IsFree(chunk.empty_tick + 1)) {
            ++it;
            continue;
        }
        free_slot_count -= chunk.free_offsets.size();
        // bbport arena repack: its transfer buffer over the chunk goes first (its copies are done:
        // they went before the submission that emptied the chunk).
        if (const auto helper = repack_helpers.find(memory); helper != repack_helpers.end()) {
            instance.GetDevice().destroyBuffer(helper->second);
            repack_helpers.erase(helper);
        }
        if (repack_source == memory) {
            repack_source = VK_NULL_HANDLE;
        }
        BbStats::residency_chunks_freed.fetch_add(1, std::memory_order_relaxed);
        instance.GetDevice().freeMemory(vk::DeviceMemory{memory});
        BbStats::residency_alloc_bytes.fetch_sub(chunk.size, std::memory_order_relaxed);
        BbStats::device_free_bytes.fetch_add(chunk.size, std::memory_order_relaxed);
        BbStats::vram_chunks_freed_bytes.fetch_add(chunk.size, std::memory_order_relaxed);
        it = residency_chunks.erase(it);
        NoteResidencyUnused();
    }
}

bool BufferCache::RepackEnabled() {
    // bbport BB_ARENA_REPACK: 1 on, 0 off; unset: on with BB_UMA (decided after the probes: the
    // first call comes from the maintenance of the first packet).
    static const bool on = [] {
        const char* env = std::getenv("BB_ARENA_REPACK");
        const bool enabled = env && env[0] ? env[0] != '0' : UmaActive();
        if (enabled) {
            BbStats::arena_repack_on.store(1, std::memory_order_relaxed);
        }
        return enabled;
    }();
    return on;
}

std::optional<std::pair<vk::DeviceMemory, u64>> BufferCache::RepackSlot(VkDeviceMemory source) {
    // The fullest chunk with a free slot (not the one being emptied), then the current chunk's tail.
    auto best = residency_chunks.end();
    for (auto it = residency_chunks.begin(); it != residency_chunks.end(); ++it) {
        if (it->first != source && !it->second.free_offsets.empty() &&
            (best == residency_chunks.end() || it->second.used > best->second.used)) {
            best = it;
        }
    }
    if (best != residency_chunks.end()) {
        const u64 offset = best->second.free_offsets.back();
        best->second.free_offsets.pop_back();
        best->second.used += block_size;
        --free_slot_count;
        NoteResidencyUnused();
        return std::pair<vk::DeviceMemory, u64>{vk::DeviceMemory{best->first}, offset};
    }
    const auto current = static_cast<VkDeviceMemory>(residency_memory);
    if (current && current != source && residency_used + block_size <= residency_size) {
        const u64 offset = residency_used;
        residency_used += block_size;
        residency_chunks[current].used += block_size;
        NoteResidencyUnused();
        return std::pair<vk::DeviceMemory, u64>{residency_memory, offset};
    }
    return std::nullopt;
}

vk::Buffer BufferCache::RepackHelper(VkDeviceMemory memory) {
    if (const auto it = repack_helpers.find(memory); it != repack_helpers.end()) {
        return it->second;
    }
    const auto chunk = residency_chunks.find(memory);
    if (chunk == residency_chunks.end()) {
        return {};
    }
    const auto device = instance.GetDevice();
    const auto [result, helper] = device.createBuffer({
        .size = chunk->second.size,
        .usage = vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst,
        .sharingMode = vk::SharingMode::eExclusive,
    });
    if (result != vk::Result::eSuccess) {
        return {};
    }
    // Any memory type residency comes from: the arena's, and the system-memory fallback.
    const auto requirements = device.getBufferMemoryRequirements(helper);
    const bool fits =
        (requirements.memoryTypeBits & arena_memory_type_bits) == arena_memory_type_bits &&
        (!arena_fallback_type_index || ((requirements.memoryTypeBits >> *arena_fallback_type_index) & 1)) &&
        requirements.size <= chunk->second.size;
    if (!fits || device.bindBufferMemory(helper, vk::DeviceMemory{memory}, 0) != vk::Result::eSuccess) {
        device.destroyBuffer(helper);
        return {};
    }
    repack_helpers[memory] = helper;
    return helper;
}

void BufferCache::RepackResidency(u32 now) {
    if (repack_off || non_sparse_arenas || GuestInPlace() || LayerActive() || now == repack_second ||
        !RepackEnabled()) {
        return;
    }
    repack_second = now;
    const auto device = instance.GetDevice();
    if (!repack_moves.empty()) {
        return; // the last batch has not gone out yet
    }
    if (repack_value != 0) {
        const auto [result, done] = device.getSemaphoreCounterValue(repack_semaphore);
        if (result != vk::Result::eSuccess || done < repack_value) {
            return; // its copies are still running: one batch at a time
        }
    }
    static const u64 threshold = [] {
        const char* env = std::getenv("BB_ARENA_REPACK_MB");
        return (env && *env ? std::strtoull(env, nullptr, 10) : 128) << 20;
    }();
    static const u64 rate = [] {
        const char* env = std::getenv("BB_ARENA_REPACK_MBPS");
        return (env && *env ? std::strtoull(env, nullptr, 10) : 32) << 20;
    }();
    u64 allocated = 0;
    for (const auto& [memory, chunk] : residency_chunks) {
        allocated += chunk.size;
    }
    const u64 free_bytes = free_slot_count * block_size;
    if (free_bytes == 0 || (free_bytes < threshold && free_bytes * 4 <= allocated)) {
        repack_source = VK_NULL_HANDLE;
        return;
    }
    // The source: the emptiest chunk (not the current one, nor one filled in the last 10 s) whose
    // copies the free slots of the others (and the current chunk's tail) can take; kept until empty.
    const auto current = static_cast<VkDeviceMemory>(residency_memory);
    const u64 tail_blocks = current && residency_size > residency_used
                                ? (residency_size - residency_used) >> block_shift
                                : 0;
    const auto fits_elsewhere = [&](const ResidencyChunk& chunk) {
        return (chunk.used >> block_shift) <= free_slot_count - chunk.free_offsets.size() + tail_blocks;
    };
    auto source = residency_chunks.find(repack_source);
    if (source == residency_chunks.end() || source->first == current || source->second.used == 0 ||
        !fits_elsewhere(source->second)) {
        source = residency_chunks.end();
        for (auto it = residency_chunks.begin(); it != residency_chunks.end(); ++it) {
            if (it->first == current || it->second.used == 0 || now - it->second.filled_second < 10 ||
                !fits_elsewhere(it->second)) {
                continue;
            }
            if (source == residency_chunks.end() || it->second.used < source->second.used) {
                source = it;
            }
        }
        if (source == residency_chunks.end()) {
            repack_source = VK_NULL_HANDLE;
            return;
        }
        repack_source = source->first;
    }
    // Its copies, at most the second's budget.
    const u64 budget = std::max<u64>(rate >> block_shift, 1);
    std::vector<std::pair<u64, u64>> live; // block, byte offset in the source
    for (const auto& range : resident_ranges) {
        if (static_cast<VkDeviceMemory>(range.memory) != repack_source) {
            continue;
        }
        for (u64 block = range.start; block < range.end && live.size() < budget; ++block) {
            live.emplace_back(block, (range.offset + (block - range.start)) << block_shift);
        }
        if (live.size() >= budget) {
            break;
        }
    }
    if (live.empty()) {
        source->second.filled_second = now; // bytes no copy holds: not looked at for a while
        repack_source = VK_NULL_HANDLE;
        return;
    }
    if (!repack_pool) {
        const auto [pool_result, pool] = device.createCommandPool({
            .flags = vk::CommandPoolCreateFlagBits::eResetCommandBuffer,
            .queueFamilyIndex = instance.GetGraphicsQueueFamilyIndex(),
        });
        const vk::SemaphoreTypeCreateInfo timeline{.semaphoreType = vk::SemaphoreType::eTimeline,
                                                   .initialValue = 0};
        const auto [sema_result, sema] = device.createSemaphore({.pNext = &timeline});
        vk::Result alloc_result = vk::Result::eErrorInitializationFailed;
        if (pool_result == vk::Result::eSuccess) {
            auto [result, buffers] = device.allocateCommandBuffers({
                .commandPool = pool,
                .level = vk::CommandBufferLevel::ePrimary,
                .commandBufferCount = 2,
            });
            alloc_result = result;
            if (result == vk::Result::eSuccess) {
                repack_cmdbufs = {buffers[0], buffers[1]};
            }
        }
        if (pool_result != vk::Result::eSuccess || sema_result != vk::Result::eSuccess ||
            alloc_result != vk::Result::eSuccess) {
            if (pool_result == vk::Result::eSuccess) {
                device.destroyCommandPool(pool);
            }
            if (sema_result == vk::Result::eSuccess) {
                device.destroySemaphore(sema);
            }
            repack_off = true;
            std::printf("Guest memory: arena repack off: no command pool or semaphore for its copies\n");
            return;
        }
        repack_pool = pool;
        repack_semaphore = sema;
        std::printf("Guest memory: arena repack on: over %llu MiB (or a quarter) of free VRAM copy slots, "
                    "the emptiest chunk's copies move into fuller chunks, %llu MiB a second at most "
                    "(BB_ARENA_REPACK_MB, BB_ARENA_REPACK_MBPS)\n",
                    (unsigned long long)(threshold >> 20), (unsigned long long)(rate >> 20));
        std::fflush(stdout);
    }
    // Each copy moves: its new slot, a GPU copy of its bytes before the next submission (still at the
    // old slot then), then its arena place bound to the new slot (SubmitPendingArenaBinds: the binds
    // wait for the copies). Work recorded in this submission already runs after the binds: it reads
    // and writes the new slot, which holds the bytes of everything submitted before.
    u64 moved = 0;
    for (const auto& [block, old_offset] : live) {
        const VAddr address = block << block_shift;
        const Buffer* arena = address_space[block >> blocks_per_arena_page_shift];
        if (!arena || !arena->IsInBounds(address, block_size)) {
            continue;
        }
        const auto slot = RepackSlot(repack_source);
        if (!slot) {
            break;
        }
        const vk::Buffer helper = RepackHelper(static_cast<VkDeviceMemory>(slot->first));
        if (!helper) {
            ReleaseResidencySlot(slot->first, slot->second);
            repack_off = true;
            std::printf("Guest memory: arena repack off: the driver refused a transfer buffer over a "
                        "residency chunk\n");
            break;
        }
        repack_moves.push_back({arena->Handle(), arena->Offset(address), helper, slot->second});
        resident_ranges.Subtract(block, block + 1);
        Backing backing;
        backing.start = block;
        backing.end = block + 1;
        backing.memory = slot->first;
        backing.offset = slot->second >> block_shift;
        resident_ranges.Add(backing);
        for (const auto& covering : arenas) {
            if (covering.cpu_addr <= address && address - covering.cpu_addr < covering.size_bytes) {
                BindsForArena(&covering)->binds.emplace_back(vk::SparseMemoryBind{
                    .resourceOffset = address - covering.cpu_addr,
                    .size = block_size,
                    .memory = slot->first,
                    .memoryOffset = slot->second,
                });
            }
        }
        ReleaseResidencySlot(vk::DeviceMemory{repack_source}, old_offset);
        residency_chunks[static_cast<VkDeviceMemory>(slot->first)].filled_second = now;
        ++moved;
    }
    if (moved == 0) {
        return;
    }
    bind_wait_tick = std::max(bind_wait_tick, scheduler.CurrentTick() - 1);
    const u64 total = BbStats::arena_repack_moved_bytes.fetch_add(moved << block_shift) +
                      (moved << block_shift);
    if (const auto it = residency_chunks.find(repack_source);
        it != residency_chunks.end() && it->second.used == 0) {
        const u64 emptied = BbStats::arena_repack_emptied.fetch_add(1) + 1;
        repack_source = VK_NULL_HANDLE;
        if ((emptied & (emptied - 1)) == 0 || emptied % 16 == 0) {
            std::printf("Guest memory: arena repack emptied a VRAM chunk (%llu emptied, %llu MiB of "
                        "copies moved so far, %llu chunks)\n",
                        (unsigned long long)emptied, (unsigned long long)(total >> 20),
                        (unsigned long long)residency_chunks.size());
            std::fflush(stdout);
        }
    }
}

void BufferCache::SubmitRepackCopies(const std::vector<RepackMove>& moves, u64 value) {
    std::scoped_lock lk{repack_mutex};
    const auto device = instance.GetDevice();
    const u32 slot = static_cast<u32>(value & 1);
    if (repack_cmd_value[slot] != 0) {
        // The batch before last: long done (RepackResidency starts one when the last is done).
        const vk::SemaphoreWaitInfo wait{
            .semaphoreCount = 1,
            .pSemaphores = &repack_semaphore,
            .pValues = &repack_cmd_value[slot],
        };
        (void)device.waitSemaphores(wait, UINT64_MAX);
    }
    const vk::CommandBuffer cmd = repack_cmdbufs[slot];
    (void)cmd.reset();
    (void)cmd.begin({.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    // After everything submitted before (the old slots hold their last bytes), before what follows.
    const vk::MemoryBarrier before{
        .srcAccessMask = vk::AccessFlagBits::eMemoryWrite,
        .dstAccessMask = vk::AccessFlagBits::eTransferRead | vk::AccessFlagBits::eTransferWrite,
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eAllCommands, vk::PipelineStageFlagBits::eTransfer,
                        {}, before, {}, {});
    std::vector<vk::BufferCopy> regions;
    for (std::size_t i = 0; i < moves.size();) {
        regions.clear();
        std::size_t j = i;
        for (; j < moves.size() && moves[j].arena == moves[i].arena && moves[j].helper == moves[i].helper;
             ++j) {
            regions.push_back({moves[j].arena_offset, moves[j].helper_offset, block_size});
        }
        cmd.copyBuffer(moves[i].arena, moves[i].helper, regions);
        i = j;
    }
    const vk::MemoryBarrier after{
        .srcAccessMask = vk::AccessFlagBits::eTransferWrite,
        .dstAccessMask = vk::AccessFlagBits::eMemoryRead | vk::AccessFlagBits::eMemoryWrite,
    };
    cmd.pipelineBarrier(vk::PipelineStageFlagBits::eTransfer, vk::PipelineStageFlagBits::eAllCommands,
                        {}, after, {}, {});
    (void)cmd.end();
    const vk::TimelineSemaphoreSubmitInfo timeline{
        .signalSemaphoreValueCount = 1,
        .pSignalSemaphoreValues = &value,
    };
    const vk::SubmitInfo submit{
        .pNext = &timeline,
        .commandBufferCount = 1,
        .pCommandBuffers = &cmd,
        .signalSemaphoreCount = 1,
        .pSignalSemaphores = &repack_semaphore,
    };
    const auto result = instance.GetGraphicsQueue().submit(submit, {});
    if (result == vk::Result::eErrorDeviceLost) {
        Vulkan::Breadcrumbs::ReportDeviceLost("submit");
    }
    ASSERT_MSG(result == vk::Result::eSuccess, "Arena repack copies refused: {}", vk::to_string(result));
    repack_cmd_value[slot] = value;
}

bool BufferCache::VramEligible(u64 block, bool garlic_known) {
    if (!GarlicInVram() || dynamic_blocks.Contains(block)) {
        return false;
    }
    // Diagnostics: BB_GARLIC_VRAM_RANGE=begin,end keeps VRAM copies to guest addresses in
    // [begin, end) (finding the block whose copy goes stale by halving the range).
    static const std::pair<u64, u64> vram_range = [] {
        const char* env = std::getenv("BB_GARLIC_VRAM_RANGE");
        char* end = nullptr;
        const u64 begin = env ? std::strtoull(env, &end, 0) : 0;
        return std::pair<u64, u64>{begin, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull};
    }();
    if ((block << block_shift) < vram_range.first || (block << block_shift) >= vram_range.second) {
        return false;
    }
    if (LayerMode()) {
        return LayerEligible(block);
    }
    if (!WriteTracking()) {
        // Every byte last written by a loader or by the GPU.
        bool known = true;
        asset_bytes.ForEachGap(block << block_shift, (block + 1) << block_shift,
                               [&](u64 start, u64 end) {
                                   known = known && gpu_written_bytes.Contains(start, end);
                               });
        // Any memory type: what decides is that every write there is one we hear of (Onion data
        // the CPU keeps writing is written by code we do not hear of, so it is not known data).
        return known;
    }
    int prot = 0, type = -1;
    uintptr_t vma_end = 0;
    return garlic_known ||
           (runtime_memory_vma_info(block << block_shift, &prot, &type, &vma_end) && type == 3);
}

/// bbport BB_UMA: the lowest page of [from, address] in the runtime's direct mapping holding
/// `address` (at `phys`, ending at `end`). A mapping is contiguous: a binary search over the pages.
static VAddr UmaMappingFloor(VAddr from, VAddr address, u64 phys, uintptr_t end) {
    const auto same = [&](VAddr va) {
        u64 at = 0;
        uintptr_t at_end = 0;
        return runtime_memory_direct_phys(va, &at, &at_end) && at_end == end &&
               at == phys - (address - va);
    };
    from &= ~VAddr(4095);
    if (from >= address || same(from)) {
        return std::min(from, address);
    }
    u64 lo = from >> 12, hi = address >> 12; // lo outside the mapping, hi inside
    while (hi - lo > 1) {
        const u64 mid = lo + (hi - lo) / 2;
        (same(mid << 12) ? hi : lo) = mid;
    }
    return hi << 12;
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::UmaDirect(VAddr device_addr, u32 size,
                                                                     bool is_written,
                                                                     bool is_texel_buffer) {
    BbUma::Counters& counters = BbUma::counters;
    // Only buffer bindings of an enabled class read shared memory live; everything else (textures,
    // DMA, labels, downloads: Class::None) takes copy mode's path.
    const BbUma::Class cls = BbUma::Current();
    const auto by_class = [&](std::size_t kind) {
        counters.refused_by[static_cast<std::size_t>(cls)][kind].fetch_add(1,
                                                                          std::memory_order_relaxed);
    };
    if (!BbUma::ClassAllowed(cls)) {
        counters.refused_class[static_cast<std::size_t>(cls)].fetch_add(1, std::memory_order_relaxed);
        return std::nullopt;
    }
    // A GPU write into shared memory would have to be tracked against copy mode's copies of the
    // same bytes (the arena): written bindings take copies for now.
    if (is_written) {
        counters.refused_written.fetch_add(1, std::memory_order_relaxed);
        by_class(5);
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true, std::memory_order_relaxed)) {
            std::printf("UMA: written bindings are not shared yet (class %s): they take copies as in "
                        "copy mode\n",
                        BbUma::ClassName(cls));
        }
        return std::nullopt;
    }
    // The verdict of the same range last time, per thread, without a lock (the GPU thread asks for
    // every binding; the lookups below took ~20 us a draw on the Thor). Kinds and what keeps them:
    //   Direct           the runtime's mapping table (its generation) and BbUma::verdict_epoch
    //                    (dynamic marks, GPU writes over armed blocks, images becoming GPU-written);
    //                    not for texel buffers (any image or metadata there counts: evaluated);
    //   Mapping / Cross  the mapping table (phys and mapping bounds; the granule size is fixed);
    //   Dynamic          the mapping table (marks are dropped only when the mapping changes).
    // GPU data, image and backoff refusals and promotions are not remembered (evaluated each time).
    enum class Verdict : u8 { None, Direct, Mapping, Cross, Dynamic };
    struct Memo {
        VAddr address = 0;
        u32 size = 0;
        bool texel = false;
        Verdict verdict = Verdict::None;
        u64 generation = 1, epoch = 0;
        std::pair<const Buffer*, u64> source{};
        const BbGuestMemory::Chunk* chunk = nullptr; ///< Direct: the granule (UmaUse)
    };
    thread_local std::array<Memo, 1024> memos{};
    static const u64* const generation_ptr = runtime_memory_generation();
    // Read before anything is evaluated: a change during the evaluation leaves the memo stale.
    const u64 generation = __atomic_load_n(generation_ptr, __ATOMIC_ACQUIRE);
    const u64 epoch = BbUma::verdict_epoch.load(std::memory_order_acquire);
    const bool memo_usable = (generation & 1) == 0; // odd: the table is being changed
    Memo& memo = memos[((device_addr >> 4) ^ (u64(size) * 0x9E3779B1u) ^ (is_texel_buffer ? 1 : 0)) %
                       memos.size()];
    const auto bound = [&](const std::pair<const Buffer*, u64>& source) {
        counters.direct_bindings.fetch_add(1, std::memory_order_relaxed);
        counters.direct_bytes.fetch_add(size, std::memory_order_relaxed);
        BbStats::bound_in_place_bytes.fetch_add(size, std::memory_order_relaxed);
        if (BbUma::VerifyEnabled()) {
            BbUma::VerifyRecord(cls, device_addr, size, scheduler.CurrentTick());
        }
        TraceBinding(device_addr, size, false, 2);
        return std::optional<std::pair<const Buffer*, u64>>{source};
    };
    if (memo_usable && memo.address == device_addr && memo.size == size &&
        memo.texel == is_texel_buffer && memo.generation == generation) {
        switch (memo.verdict) {
        case Verdict::Mapping:
            counters.refused_mapping.fetch_add(1, std::memory_order_relaxed);
            by_class(0);
            return std::nullopt;
        case Verdict::Cross:
            counters.refused_cross.fetch_add(1, std::memory_order_relaxed);
            by_class(1);
            return std::nullopt;
        case Verdict::Dynamic:
            counters.refused_dynamic.fetch_add(1, std::memory_order_relaxed);
            by_class(2);
            return std::nullopt;
        case Verdict::Direct:
            // A granule being demoted refuses (UmaUse): evaluated again below (it may be another
            // Chunk by now, shared again).
            if (memo.epoch == epoch && UmaUse(memo.chunk, 0)) {
                counters.memo_hits.fetch_add(1, std::memory_order_relaxed);
                return bound(memo.source); // its blocks are armed (UmaArm on the first verdict)
            }
            break;
        case Verdict::None:
            break;
        }
    }
    counters.memo_misses.fetch_add(1, std::memory_order_relaxed);
    const auto remember = [&](Verdict verdict, std::pair<const Buffer*, u64> source = {},
                              const BbGuestMemory::Chunk* chunk = nullptr) {
        if (memo_usable && !(verdict == Verdict::Direct && is_texel_buffer)) {
            memo = {device_addr, size, is_texel_buffer, verdict, generation, epoch, source, chunk};
        }
    };
    // One direct mapping and one granule: the granule's buffer holds the whole range.
    u64 phys = 0;
    uintptr_t mapping_end = 0;
    if (!runtime_memory_direct_phys(device_addr, &phys, &mapping_end) ||
        device_addr + size > mapping_end) {
        counters.refused_mapping.fetch_add(1, std::memory_order_relaxed);
        by_class(0);
        remember(Verdict::Mapping);
        return std::nullopt;
    }
    const u64 granule = BbGuestMemory::UmaGranuleBytes();
    const u64 first = Common::AlignDown(phys, granule);
    if (phys + size > first + granule) {
        counters.refused_cross.fetch_add(1, std::memory_order_relaxed);
        by_class(1);
        remember(Verdict::Cross);
        return std::nullopt;
    }
    // Memory the CPU rewrote while it was bound in place (its write trap fired, a write was
    // announced, or verify saw it change): a per-frame buffer. Copies keep the draw's own data.
    if (BbUma::Dynamic::Any(device_addr, size)) {
        counters.refused_dynamic.fetch_add(1, std::memory_order_relaxed);
        by_class(2);
        remember(Verdict::Dynamic);
        return std::nullopt;
    }
    // Newer data the GPU wrote into the arena's copy (copy mode's tracking): the copy is read, in
    // stream order, until the CPU's access brought it back (DownloadMemory).
    if (IsRegionGpuModified(device_addr, size) || gpu_modified_ranges.Intersects(device_addr, size)) {
        counters.refused_gpu_data.fetch_add(1, std::memory_order_relaxed);
        by_class(3);
        return std::nullopt;
    }
    // Memory under an image the GPU writes (render or depth target, storage image) is not data both
    // sides use as a buffer: the GPU's own data lives in the image. A texel buffer over metadata or
    // any image is synced from it on copy mode's path (SynchronizeMemoryFromImage).
    if (texture_cache.OverlapsGpuImage(device_addr, size) ||
        (is_texel_buffer && (texture_cache.IsMeta(device_addr) ||
                             texture_cache.FindImageFromRange(device_addr, size)))) {
        counters.refused_image.fetch_add(1, std::memory_order_relaxed);
        by_class(4);
        return std::nullopt;
    }
    // Memory not armed yet is armed whole (its 2 MiB regions) below; past BB_UMA_MAX_MAPS memory
    // mappings nothing new is armed, and an unarmed range is never bound without its trap: a copy
    // (and no promotion: a new shared granule is a new mapping too).
    const bool needs_arming = !BbUma::Dynamic::AllArmed(device_addr, size);
    const auto refuse_maps_cap = [&] {
        counters.refused_maps_cap.fetch_add(1, std::memory_order_relaxed);
        by_class(7);
        return std::nullopt;
    };
    if (needs_arming && !BbUma::Maps::ArmingAllowed()) {
        return refuse_maps_cap();
    }
    const auto refuse_demoting = [&] {
        counters.refused_demoting.fetch_add(1, std::memory_order_relaxed);
        by_class(8);
        return std::nullopt;
    };
    const BbGuestMemory::Chunk* chunk = BbGuestMemory::Find(phys);
    // A granule being demoted (UmaDemoterLoop): copies until it is back in the memfd.
    if (chunk && chunk->demoting.load(std::memory_order_acquire)) {
        return refuse_demoting();
    }
    if (!chunk) {
        // A granule the runtime just refused (executable memory, busy) is not asked again for a few
        // seconds: the binding takes copy mode's path meanwhile.
        const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
        if (const auto failed = uma_failed_granules.find(first / granule);
            failed != uma_failed_granules.end() && now - failed->second < 5) {
            counters.refused_backoff.fetch_add(1, std::memory_order_relaxed);
            by_class(6);
            return std::nullopt;
        }
        // ... nor one demoted a moment ago (BB_UMA_REPROMOTE_S): no ping-pong.
        const u64 granule_index = first / granule;
        const u32 demoted = uma_demoted_second && granule_index < uma_granule_total
                                ? uma_demoted_second[granule_index].load(std::memory_order_relaxed)
                                : 0;
        if (demoted != 0 && now - demoted < UmaRepromoteSeconds()) {
            counters.refused_backoff.fetch_add(1, std::memory_order_relaxed);
            by_class(6);
            return std::nullopt;
        }
        // bbport BB_TEX_HOME_FIRST: a granule mostly under sampled textures is left to Plan A
        // (textures homed in the GPU free more there than a shared buffer saves); copy mode here.
        if (BbTexHome::First()) {
            const VAddr granule_va = device_addr - (phys - first);
            const auto textured = texture_cache.SampledTextureBytes(granule_va, granule);
            if (!textured || *textured * 100 > granule * BbTexHome::FirstPercent()) {
                counters.refused_texture_first.fetch_add(1, std::memory_order_relaxed);
                by_class(6);
                uma_failed_granules[first / granule] = now;
                return std::nullopt;
            }
        }
        counters.promote_requests.fetch_add(1, std::memory_order_relaxed);
        if (!BbGuestMemory::UmaPromote(first, granule) ||
            (chunk = BbGuestMemory::Find(phys)) == nullptr) {
            counters.promote_failures.fetch_add(1, std::memory_order_relaxed);
            by_class(6);
            uma_failed_granules[first / granule] = now;
            return std::nullopt;
        }
        if (demoted != 0) {
            counters.repromotions.fetch_add(1, std::memory_order_relaxed);
        }
    }
    // The granule's buffer (an ordinary buffer bound to its dma-buf memory, made once).
    const BbGuestMemory::Chunk* used = nullptr;
    const auto source = GuestChunkSource(device_addr, size, &used);
    if (!source) {
        if (used && used->retired.load(std::memory_order_acquire)) {
            return refuse_demoting();
        }
        counters.refused_cross.fetch_add(1, std::memory_order_relaxed);
        by_class(1);
        return std::nullopt;
    }
    // The demoter waits for the tick published here; a demotion begun meanwhile refuses.
    if (!UmaUse(used, device_addr - (phys - first))) {
        return refuse_demoting();
    }
    // The first CPU write there from now on makes its regions dynamic (one-shot write traps, armed
    // per 2 MiB region within the mapping and the granule).
    if (needs_arming) {
        const VAddr granule_va = device_addr - (phys - first);
        const VAddr region_va = Common::AlignDown(device_addr, BbUma::Dynamic::RegionBytes);
        const VAddr clip_begin = UmaMappingFloor(std::max(granule_va, region_va), device_addr, phys,
                                                 mapping_end);
        const VAddr clip_end = std::min<VAddr>(granule_va + granule, mapping_end);
        if (!page_manager.UmaArm(device_addr, size, clip_begin, clip_end)) {
            return refuse_maps_cap();
        }
    }
    remember(Verdict::Direct, *source, used);
    static std::atomic<u64> reports{0};
    if (const u64 n = reports.fetch_add(1, std::memory_order_relaxed); (n & (n + 1)) == 0) {
        std::printf("Guest memory: %llu bindings (%llu MiB) bound in place through shared granule "
                    "buffers; refused: %llu crossing a granule, %llu outside one direct mapping, "
                    "%llu written, %llu GPU data, %llu image, %llu dynamic (%llu blocks dynamic, "
                    "%llu armed; regions %llu armed, %llu dynamic), %llu maps cap; verdict memo "
                    "%llu hits / %llu misses\n",
                    (unsigned long long)counters.direct_bindings.load(),
                    (unsigned long long)(counters.direct_bytes.load() >> 20),
                    (unsigned long long)counters.refused_cross.load(),
                    (unsigned long long)counters.refused_mapping.load(),
                    (unsigned long long)counters.refused_written.load(),
                    (unsigned long long)counters.refused_gpu_data.load(),
                    (unsigned long long)counters.refused_image.load(),
                    (unsigned long long)counters.refused_dynamic.load(),
                    (unsigned long long)counters.dynamic_blocks.load(),
                    (unsigned long long)counters.watch_armed.load(),
                    (unsigned long long)counters.armed_regions.load(),
                    (unsigned long long)counters.dynamic_regions.load(),
                    (unsigned long long)counters.refused_maps_cap.load(),
                    (unsigned long long)counters.memo_hits.load(),
                    (unsigned long long)counters.memo_misses.load());
    }
    return bound(*source);
}

void BufferCache::NoteArenaResident(u64 block) {
    if (!arena_class_table) {
        arena_class_entries = (u64{1} << 40) >> block_shift;
        void* mem = mmap(nullptr, arena_class_entries, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (mem == MAP_FAILED) {
            arena_class_entries = 0;
            return;
        }
        arena_class_table = static_cast<std::atomic<u8>*>(mem);
    }
    if (block >= arena_class_entries ||
        arena_class_table[block].load(std::memory_order_relaxed) != 0) {
        return;
    }
    const auto cls = static_cast<u8>(BbUma::Current());
    // Were its guest pages in RAM before the GPU wanted them (the upload that follows reads them
    // and commits them)? A shared granule is; else what mincore says of the guest mapping (the
    // memfd's pages: written or read by the CPU, or by a loader).
    const VAddr address = block << block_shift;
    bool touched = false;
    u64 phys = 0;
    uintptr_t mapping_end = 0;
    if (runtime_memory_direct_phys(address, &phys, &mapping_end) &&
        runtime_memory_granule_shared(phys)) {
        touched = true;
    } else {
        std::array<unsigned char, 64> pages{};
        const u64 bytes = std::min<u64>(u64{1} << block_shift, pages.size() * 4_KB);
        if (mincore(reinterpret_cast<void*>(address), bytes, pages.data()) == 0) {
            for (u64 i = 0; i < bytes / 4_KB && !touched; ++i) {
                touched = pages[i] & 1;
            }
        } else if (errno != ENOMEM) {
            BbUma::counters.arena_mincore_failures.fetch_add(1, std::memory_order_relaxed);
        }
    }
    arena_class_table[block].store(static_cast<u8>(0x80 | (touched ? 8 : 0) | cls),
                                   std::memory_order_relaxed);
    BbUma::counters.arena_bytes[cls][touched ? 1 : 0].fetch_add(u64{1} << block_shift,
                                                                std::memory_order_relaxed);
}

void BufferCache::NoteArenaReleased(u64 block) {
    if (!arena_class_table || block >= arena_class_entries) {
        return;
    }
    const u8 entry = arena_class_table[block].exchange(0, std::memory_order_relaxed);
    if (entry == 0) {
        return;
    }
    BbUma::counters.arena_bytes[entry & 7][(entry & 8) ? 1 : 0].fetch_sub(
        u64{1} << block_shift, std::memory_order_relaxed);
}

bool BufferCache::UmaAnyShared(VAddr addr, u64 size) {
    if (size == 0) {
        return false;
    }
    const u64 granule = BbGuestMemory::UmaGranuleBytes();
    constexpr u64 Page = 16_KB; // the guest's pages: a direct mapping starts on one
    const VAddr end = addr + size;
    for (VAddr at = addr; at < end;) {
        u64 phys = 0;
        uintptr_t mapping_end = 0;
        if (!runtime_memory_direct_phys(at, &phys, &mapping_end) || mapping_end <= at) {
            at = Common::AlignDown(at, Page) + Page;
            continue;
        }
        if (runtime_memory_granule_shared(phys)) {
            return true;
        }
        // To the next granule of this mapping (or its end).
        const u64 step = granule - (phys & (granule - 1));
        at = std::min<VAddr>(static_cast<VAddr>(mapping_end), at + step);
    }
    return false;
}

bool BufferCache::DmaDstInPlace(VAddr addr, u64 size) const {
    // bbport BB_UMA: the game reads what a DMA wrote with the CPU: a GPU-only write over a shared
    // granule left its memory stale (the arena's copy had the data). So copy mode's choice, unless
    // BB_UMA_DMA_GPU=1 (the GPU, in stream order).
    if (UmaActive() && !LayerActive() && !BbUma::DmaGpu()) {
        return false;
    }
    return IsAnyInPlace(addr, size);
}

// ---- bbport BB_UMA: demotion of shared granules (docs/ANDROID_UNIFIED_MEMORY_PLAN.md, "Demotion") ----

static u32 EnvSeconds(const char* name, u32 fallback, u32 max) {
    const char* env = std::getenv(name);
    if (!env || !*env) {
        return fallback;
    }
    return static_cast<u32>(std::min<unsigned long long>(std::strtoull(env, nullptr, 10), max));
}

bool BufferCache::UmaDemoteEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_UMA_DEMOTE");
        return !(env && env[0] == '0');
    }();
    return on;
}

u32 BufferCache::UmaDemoteIdleSeconds() {
    static const u32 seconds = EnvSeconds("BB_UMA_DEMOTE_IDLE_S", 20, 3600);
    return seconds;
}

u32 BufferCache::UmaDemoteDynamicPercent() {
    static const u32 percent = EnvSeconds("BB_UMA_DEMOTE_DYNAMIC_PCT", 0, 100);
    return percent;
}

u32 BufferCache::UmaRepromoteSeconds() {
    static const u32 seconds = EnvSeconds("BB_UMA_REPROMOTE_S", 30, 3600);
    return seconds;
}

bool BufferCache::UmaUse(const BbGuestMemory::Chunk* chunk, VAddr granule_va) {
    if (!chunk) {
        return false;
    }
    // The tick first (the largest one: threads read CurrentTick at different moments), then the flag.
    // The demoter sets the flag, then reads the tick (both sequentially consistent): a binding that
    // finds the flag clear has its tick (or a larger one) seen by the demoter, which waits for it.
    const u64 tick = scheduler.CurrentTick();
    u64 seen = chunk->last_tick.load(std::memory_order_seq_cst);
    while (seen < tick &&
           !chunk->last_tick.compare_exchange_weak(seen, tick, std::memory_order_seq_cst)) {
    }
    if (chunk->demoting.load(std::memory_order_seq_cst)) {
        return false;
    }
    const u32 now = std::max<u32>(BbStats::coarse_second.load(std::memory_order_relaxed), 1);
    if (chunk->last_second.load(std::memory_order_relaxed) != now) {
        chunk->last_second.store(now, std::memory_order_relaxed);
    }
    if (granule_va != 0 && chunk->granule_va.load(std::memory_order_relaxed) != granule_va) {
        chunk->granule_va.store(granule_va, std::memory_order_relaxed);
    }
    return true;
}

void BufferCache::UmaReleaseGranule(const BbGuestMemory::Chunk* chunk) {
    {
        // No wrapper is made for it from now on (GuestChunkSource checks under this lock).
        std::scoped_lock lk{uma_chunk_buffers_mutex};
        chunk->retired.store(true, std::memory_order_seq_cst);
        if (const auto it = uma_chunk_buffers.find(chunk->index);
            it != uma_chunk_buffers.end() && it->second.chunk == chunk) {
            uma_chunk_buffers.erase(it);
        }
    }
    BbGuestMemory::UmaRetire(chunk);
}

void BufferCache::UmaDemoterLoop(std::stop_token stop) {
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "BbUmaDemote");
    setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), 10); // this thread only
#endif
    using BbGuestMemory::Chunk;
    const u64 granule = BbGuestMemory::UmaGranuleBytes();
    const u64 granule_blocks = std::max<u64>(granule >> BbUma::Dynamic::BlockShift, 1);
    enum Reason : u8 { Released, IdleDynamic, Idle };
    struct Pending {
        const Chunk* chunk;
        u64 phys;
        u64 wait_tick; ///< the GPU past it: no work left that binds the granule in place
        Reason reason;
        u32 tries;
    };
    std::vector<Pending> pending;
    std::vector<u8> info;
    std::unordered_map<u64, u32> skip_until; ///< granule -> second: given up, not tried before then
    bool announced = false;
    u64 reported = 0;
    auto& counters = BbUma::counters;
    // Dynamic 64 KiB blocks of the granule (by the guest address a binding saw it at).
    const auto dynamic_blocks = [&](const Chunk* chunk) {
        const u64 va = chunk->granule_va.load(std::memory_order_relaxed);
        u64 count = 0;
        for (u64 b = 0; va != 0 && b < granule_blocks; ++b) {
            count += BbUma::Dynamic::IsDynamic((va >> BbUma::Dynamic::BlockShift) + b) ? 1 : 0;
        }
        return count;
    };
    while (!stop.stop_requested()) {
        {
            std::unique_lock lk{uma_demoter_mutex};
            uma_demoter_wake.wait_for(lk, stop, std::chrono::seconds{1}, [] { return false; });
        }
        if (stop.stop_requested()) {
            break;
        }
        const std::size_t total = BbGuestMemory::UmaGranuleScan(nullptr, 0);
        if (total == 0) {
            continue; // the runtime has no granules (yet)
        }
        if (!announced) {
            announced = true;
            std::printf("UMA: demotion on: granules with no direct memory allocated, or bound in place "
                        "by nothing for %u s%s, go back to the memfd; no promotion for %u s after "
                        "(BB_UMA_DEMOTE_IDLE_S, BB_UMA_DEMOTE_DYNAMIC_PCT, BB_UMA_REPROMOTE_S)\n",
                        UmaDemoteIdleSeconds(),
                        UmaDemoteDynamicPercent()
                            ? fmt::format(" with {}% of their blocks dynamic", UmaDemoteDynamicPercent()).c_str()
                            : "",
                        UmaRepromoteSeconds());
            std::fflush(stdout);
        }
        const u32 now = std::max<u32>(BbStats::coarse_second.load(std::memory_order_relaxed), 1);
        // 1. Granules marked: demoted once the GPU is past their last binding in place.
        Vulkan::Semaphore& work = *scheduler.GetWorkSemaphore();
        if (!pending.empty()) {
            work.Refresh();
        }
        for (auto it = pending.begin(); it != pending.end();) {
            if (!work.IsFree(it->wait_tick)) {
                ++it;
                continue;
            }
            const u64 g = it->phys / granule;
            if (BbGuestMemory::UmaDemote(it->phys, granule)) {
                if (g < uma_granule_total) {
                    uma_demoted_second[g].store(now, std::memory_order_relaxed); // before the slot clears
                }
                UmaReleaseGranule(it->chunk);
                (it->reason == Released      ? counters.demote_released
                 : it->reason == IdleDynamic ? counters.demote_idle_dynamic
                                             : counters.demote_idle)
                    .fetch_add(1, std::memory_order_relaxed);
                it = pending.erase(it);
                const u64 done = counters.demote_released.load() + counters.demote_idle_dynamic.load() +
                                 counters.demote_idle.load();
                if ((done & (done - 1)) == 0 && done != reported) {
                    reported = done;
                    const auto runtime = BbGuestMemory::UmaRuntime();
                    std::printf("UMA: %llu granules demoted (released %llu, idle-dynamic %llu, idle "
                                "%llu); shared now %llu granules (%llu MiB)\n",
                                (unsigned long long)done,
                                (unsigned long long)counters.demote_released.load(),
                                (unsigned long long)counters.demote_idle_dynamic.load(),
                                (unsigned long long)counters.demote_idle.load(),
                                (unsigned long long)runtime.shared_granules,
                                (unsigned long long)(runtime.shared_bytes >> 20));
                    std::fflush(stdout);
                }
                continue;
            }
            counters.demote_retries.fetch_add(1, std::memory_order_relaxed);
            if (++it->tries >= 5) {
                // Busy every time (kernel I/O there, too many aliases): shared it stays, bound in
                // place again; not tried for a minute.
                it->chunk->demoting.store(false, std::memory_order_seq_cst);
                BbUma::NoteVerdictChange();
                skip_until[g] = now + 60;
                counters.demote_given_up.fetch_add(1, std::memory_order_relaxed);
                it = pending.erase(it);
                continue;
            }
            ++it;
        }
        // 2. New candidates, a few a second (a demotion copies the granule's non-zero pages).
        info.resize(total);
        BbGuestMemory::UmaGranuleScan(info.data(), info.size());
        const u32 idle_seconds = UmaDemoteIdleSeconds(), dynamic_percent = UmaDemoteDynamicPercent();
        u32 released_budget = 16, idle_budget = 4;
        for (std::size_t g = 0; g < total && (released_budget != 0 || idle_budget != 0); ++g) {
            if (!(info[g] & BbGuestMemory::UmaGranuleShared)) {
                continue;
            }
            const Chunk* chunk = BbGuestMemory::Find(static_cast<u64>(g) * granule);
            if (!chunk || chunk->demoting.load(std::memory_order_acquire)) {
                continue;
            }
            if (const auto skip = skip_until.find(g); skip != skip_until.end()) {
                if (now < skip->second) {
                    continue;
                }
                skip_until.erase(skip);
            }
            const u32 last = chunk->last_second.load(std::memory_order_relaxed);
            if (last == 0) {
                chunk->last_second.store(now, std::memory_order_relaxed); // its idle time starts now
                continue;
            }
            Reason reason = Released;
            if (!(info[g] & BbGuestMemory::UmaGranuleAllocated)) {
                if (released_budget == 0) {
                    continue;
                }
                --released_budget;
            } else {
                if (idle_seconds == 0 || idle_budget == 0 || now <= last || now - last < idle_seconds) {
                    continue;
                }
                const u64 dynamic = dynamic_blocks(chunk);
                if (dynamic_percent != 0 && dynamic * 100 < granule_blocks * dynamic_percent) {
                    continue;
                }
                reason = dynamic * 2 >= granule_blocks ? IdleDynamic : Idle;
                --idle_budget;
            }
            // No new binding in place from now on; the memoized ones drop (the epoch); then the tick
            // of the last one (UmaUse) and the submission after it, which may still record a packet
            // bound before (the draw pipe binds ahead of recording).
            chunk->demoting.store(true, std::memory_order_seq_cst);
            BbUma::NoteVerdictChange();
            const u64 last_tick = chunk->last_tick.load(std::memory_order_seq_cst);
            pending.push_back({chunk, static_cast<u64>(g) * granule, last_tick + 2, reason, 0});
        }
    }
}

void BufferCache::BindInPlace(u64 start, u64 end, std::vector<ResidentBind>& out,
                              IntervalList<>& rest, bool any_type) {
    static std::atomic<u64> in_place_bytes{0}, vram_bytes{0}, reports{0};
    for (u64 block = start; block < end;) {
        const VAddr address = block << block_shift;
        u64 phys = 0;
        uintptr_t mapping_end = 0;
        const BbGuestMemory::Chunk* chunk = nullptr;
        u64 run = 0;
        // PS4 memory types as PC heaps: Onion (CPU-cached; what the CPU writes often: constants,
        // dynamic buffers) stays in place, like an upload heap the GPU reads over PCIe; Garlic
        // (what the GPU reads a lot and the CPU rarely writes: geometry, textures) gets a VRAM
        // copy kept current like a default heap (BB_GARLIC_VRAM=0: in place too).
        // Without write tracking only data whose writes we hear of may keep a VRAM copy.
        const bool garlic = !any_type && VramEligible(block);
        // LayerMode: what reaches the arena is not bound in place (no chunk memory in sparse).
        // bbport BB_UMA never comes here (GuestInPlace() is false): shared granules are bound
        // through their own buffers (UmaDirect), never sparse-bound into the arena.
        if (!garlic && !LayerMode() && runtime_memory_direct_phys(address, &phys, &mapping_end) &&
            (phys & (block_size - 1)) == 0 && (chunk = BbGuestMemory::Find(phys)) != nullptr) {
            // Whole blocks within the mapping, the chunk and the range.
            const u64 bytes = std::min<u64>({mapping_end - address, chunk->phys + chunk->size - phys,
                                             (end - block) << block_shift});
            run = bytes >> block_shift;
            // The run ends where data may keep a VRAM copy (with write tracking: Garlic, and blocks of
            // one mapping share its type).
            int prot = 0, type = -1;
            uintptr_t vma_end = 0;
            if (!any_type && GarlicInVram() &&
                (!WriteTracking() ||
                 (runtime_memory_vma_info(address, &prot, &type, &vma_end) && type == 3))) {
                for (u64 i = 1; i < run; ++i) {
                    if (VramEligible(block + i, true)) {
                        run = i;
                        break;
                    }
                }
            }
        }
        if (run == 0) {
            rest.Add({block, block + 1});
            vram_bytes.fetch_add(block_size, std::memory_order_relaxed);
            ++block;
            continue;
        }
        out.push_back({block, block + run, chunk->memory, phys - chunk->phys});
        in_place_blocks.Add({block, block + run});
        in_place_bytes.fetch_add(run << block_shift, std::memory_order_relaxed);
        block += run;
    }
    if (const u64 n = reports.fetch_add(1, std::memory_order_relaxed); (n & (n + 1)) == 0) {
        std::printf("Guest memory: %llu MiB of the arena bound in place, %llu MiB in VRAM "
                    "(Garlic, not direct memory in a guest chunk, or not block-aligned)\n",
                    (unsigned long long)(in_place_bytes.load() >> 20),
                    (unsigned long long)(vram_bytes.load() >> 20));
    }
}

void BufferCache::NoteCpuWrite(VAddr address, u64 guest_rip) {
    constexpr u32 Frames = 3, Window = 60;
    // Guest code the game's profile knows to write per-frame data: what it writes is an upload
    // heap at its first write (others after Frames writes in Window frames).
    const bool dynamic_writer = Game::IsDynamicWriter(guest_rip);
    const u64 block = address >> block_shift;
    const u32 frame = static_cast<u32>(BbStats::frame_number.load(std::memory_order_relaxed));
    std::scoped_lock lk{dynamic_mutex};
    auto& [last, frames] = cpu_write_frames[block];
    if (dynamic_writer && frames < Frames) {
        frames = Frames;
        last = frame;
        demote_requests.push_back(block);
        demotes_requested.store(true, std::memory_order_release);
        return;
    }
    if (last == frame && frames != 0) {
        return;
    }
    frames = frame - last > Window ? 1 : frames + 1;
    last = frame;
    if (frames == Frames) {
        demote_requests.push_back(block);
        demotes_requested.store(true, std::memory_order_release);
    }
}

void BufferCache::ProcessDemotions() {
    if (non_sparse_arenas) {
        return; // no VRAM copies of in-place blocks to move: nothing is rebound
    }
    // bbport: the waiting requests become ready only once their tick is submitted: rescanned
    // when a new tick began or a request came (it ran for every draw and dispatch).
    const bool requested = demotes_requested.load(std::memory_order_acquire);
    if (!requested && demotions_scanned_tick == scheduler.CurrentTick()) {
        return;
    }
    demotions_scanned_tick = scheduler.CurrentTick();
    if (requested) {
        std::scoped_lock lk{dynamic_mutex};
        for (const u64 block : demote_requests) {
            demotions_waiting.push_back({block, scheduler.CurrentTick(), true});
        }
        demote_requests.clear();
        demotes_requested.store(false, std::memory_order_release);
    }
    if (demotions_waiting.empty()) {
        return;
    }
    static std::atomic<u64> moved_bytes{0}, kept{0};
    const u64 submitted_below = scheduler.CurrentTick(); // ticks under it are submitted
    std::erase_if(demotions_waiting, [&](const Demotion& request) {
        const auto [block, tick, cpu_written, idle, force] = request;
        if (tick >= submitted_below) {
            return false; // its uploads are still being recorded
        }
        const VAddr address = block << block_shift;
        if (cpu_written) {
            dynamic_blocks.Add({block, block + 1}); // bound in place when it is next used
            if (LayerMode()) {
                layer_cpu_hot.Add({block, block + 1}); // the CPU's, not the GPU's: may be watched
            }
        }
        if (LayerMode()) {
            // Its mirror's copy goes (written by code we do not hear of, or handed out again
            // and not reloaded): in place from now on.
            if (!cpu_written && !idle && VramEligible(block)) {
                return true; // loaded again since
            }
            LayerDemote(block, block + 1, true, 3);
            return true;
        }
        if (in_place_blocks.Contains(block) || !resident_ranges.Contains(block)) {
            return true;
        }
        if (idle) {
            if (!force &&
                BbStats::coarse_second.load(std::memory_order_relaxed) -
                        group_use[address >> USE_GROUP_BITS] <
                    VramIdleSeconds()) {
                return true; // bound again since
            }
        } else if (!cpu_written && VramEligible(block)) {
            return true; // written by a loader since it was handed out again
        }
        // Data only the GPU has (in the VRAM copy) would be lost: such blocks stay.
        if (IsRegionGpuModified(address, block_size) ||
            gpu_modified_ranges.Intersects(address, block_size)) {
            kept.fetch_add(1, std::memory_order_relaxed);
            if (force) {
                BbStats::evac_kept_gpu.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
        u64 phys = 0;
        uintptr_t mapping_end = 0;
        const BbGuestMemory::Chunk* chunk = nullptr;
        if (!runtime_memory_direct_phys(address, &phys, &mapping_end) ||
            (phys & (block_size - 1)) != 0 || mapping_end - address < block_size ||
            (chunk = BbGuestMemory::Find(phys)) == nullptr) {
            if (force) {
                BbStats::evac_kept_other.fetch_add(1, std::memory_order_relaxed);
            }
            return true;
        }
        if (!address_space[block >> blocks_per_arena_page_shift]) {
            return true;
        }
        Backing backing;
        backing.start = block;
        backing.end = block + 1;
        backing.memory = chunk->memory;
        backing.offset = (phys - chunk->phys) >> block_shift;
        // Its VRAM slot is reused by a later move to VRAM (bound once this rebind is done).
        if (const auto old = resident_ranges.Find(block); old != resident_ranges.end()) {
            ReleaseResidencySlot(old->memory, (old->offset + (block - old->start)) << block_shift);
        }
        resident_ranges.Subtract(block, block + 1);
        resident_ranges.Add(backing);
        in_place_blocks.Add({block, block + 1});
        // Every arena over it: one replaced by a wider one (GetArena) still serves the shaders
        // whose device addresses (the BDA page table) were taken from it.
        for (const auto& arena : arenas) {
            if (arena.cpu_addr <= address && address - arena.cpu_addr < arena.size_bytes) {
                BindsForArena(&arena)->binds.emplace_back(vk::SparseMemoryBind{
                    .resourceOffset = address - arena.cpu_addr,
                    .size = block_size,
                    .memory = chunk->memory,
                    .memoryOffset = backing.offset << block_shift,
                });
            }
        }
        // Its uploads up to `tick` land in the VRAM copy first; the rebind waits for them.
        bind_wait_tick = std::max(bind_wait_tick, tick);
        // Never uploaded or protected again: writes go to the memory the GPU reads.
        memory_tracker->MarkRegionAsCpuModified(address, block_size);
        if (idle) {
            BbStats::vram_idle_bytes.fetch_add(block_size, std::memory_order_relaxed);
            idle_demoted.Add({block, block + 1});
            group_demoted[address >> USE_GROUP_BITS] = 1;
        }
        const u64 total = moved_bytes.fetch_add(block_size, std::memory_order_relaxed) + block_size;
        if (!idle && (total >> 20) != ((total - block_size) >> 20)) {
            std::printf("Guest memory: %llu MiB of CPU-written blocks moved in place from VRAM, "
                        "%llu blocks kept (GPU-written)\n",
                        (unsigned long long)(total >> 20), (unsigned long long)kept.load());
        }
        return true;
    });
}

std::unique_ptr<Buffer>& BufferCache::ChunkBufferFor(const BbGuestMemory::Chunk* chunk) {
    return chunk_buffers[chunk->index % chunk_buffers.size()];
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::GuestChunkSource(
    VAddr address, u64 size, const BbGuestMemory::Chunk** used) {
    u64 phys = 0;
    uintptr_t mapping_end = 0;
    const BbGuestMemory::Chunk* chunk = nullptr;
    if (size == 0 || !runtime_memory_direct_phys(address, &phys, &mapping_end) ||
        address + size > mapping_end || (chunk = BbGuestMemory::Find(phys)) == nullptr ||
        phys + size > chunk->phys + chunk->size) {
        return std::nullopt;
    }
    if (used) {
        *used = chunk;
    }
    if (BbGuestMemory::Uma()) {
        // bbport BB_UMA: shared granules number in the thousands (index = phys / granule): a map,
        // not the 256 slots of whole chunks. Under its lock: the demoter drops a granule's wrapper
        // (UmaReleaseGranule) and no new one is made for a retired Chunk (its memory is freed).
        std::scoped_lock lk{uma_chunk_buffers_mutex};
        if (chunk->retired.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        auto& entry = uma_chunk_buffers[chunk->index];
        if (entry.chunk != chunk || !entry.buffer) {
            entry.chunk = chunk;
            entry.buffer = std::make_unique<Buffer>(
                instance, chunk->size, chunk->memory,
                fmt::format("bbport guest memory {:#x}", chunk->phys));
        }
        return std::pair<const Buffer*, u64>{entry.buffer.get(), phys - chunk->phys};
    }
    auto& buffer = ChunkBufferFor(chunk);
    if (!buffer) {
        buffer = std::make_unique<Buffer>(instance, chunk->size, chunk->memory,
                                          fmt::format("bbport guest memory {:#x}", chunk->phys));
    }
    return std::pair<const Buffer*, u64>{buffer.get(), phys - chunk->phys};
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::LayerInPlace(VAddr address, u64 size,
                                                                      bool clamp_huge) {
    auto span = BbLayer::GpuMemory::Get().ResolvePrefix(address, size);
    if (!span) {
        return std::nullopt;
    }
    if (span->size != size) {
        // Shaders given (nearly) all memory as one buffer: the part the module has whole. Until
        // the paged path (MEMORY_MODULE_PLAN step 3) a range across chunks is not one buffer.
        if (!clamp_huge || size < 64_MB) {
            return std::nullopt;
        }
        static std::atomic<u32> reported{0};
        if (reported.fetch_add(1, std::memory_order_relaxed) < 8) {
            std::printf("Layer memory: binding %#llx+%#llx cut to %#llx (the rest is in another "
                        "chunk)\n",
                        (unsigned long long)address, (unsigned long long)size,
                        (unsigned long long)span->size);
        }
    }
    const auto* chunk = static_cast<const BbGuestMemory::Chunk*>(span->source->owner);
    auto& buffer = chunk_buffers[chunk->index % chunk_buffers.size()];
    if (!buffer) {
        buffer = std::make_unique<Buffer>(instance, chunk->size, chunk->memory,
                                          fmt::format("bbport guest memory {:#x}", chunk->phys));
    }
    return std::pair<const Buffer*, u64>{buffer.get(), span->offset};
}

void BufferCache::NoteLayerMiss(VAddr address, u64 size, bool is_written) {
    // Per 2 s: bindings not whole in one chunk (served by the arena: VRAM copies).
    static std::atomic<u64> misses{0}, bytes{0}, written{0};
    static std::atomic<u32> printed_second{0};
    misses.fetch_add(1, std::memory_order_relaxed);
    bytes.fetch_add(size, std::memory_order_relaxed);
    if (is_written) {
        written.fetch_add(1, std::memory_order_relaxed);
    }
    static std::atomic<u32> examples{0};
    if (examples.fetch_add(1, std::memory_order_relaxed) < 16) {
        std::printf("Layer memory: %#llx+%#llx%s not whole in one guest chunk\n",
                    (unsigned long long)address, (unsigned long long)size,
                    is_written ? " (written)" : "");
    }
    const u32 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (now - printed_second.load(std::memory_order_relaxed) >= 2) {
        printed_second.store(now, std::memory_order_relaxed);
        std::printf("Layer memory (2 s): %llu bindings, %llu MiB not whole in one guest chunk "
                    "(%llu written)\n",
                    (unsigned long long)misses.exchange(0), (unsigned long long)(bytes.exchange(0) >> 20),
                    (unsigned long long)written.exchange(0));
    }
}

void BufferCache::NoteAssetWrite(VAddr addr, u64 size) {
    if (!GuestInPlace() || WriteTracking() || size == 0) {
        return;
    }
    std::scoped_lock lk{pending_assets_mutex};
    pending_assets.push_back({addr, size, false});
    assets_pending.store(true, std::memory_order_release);
}

void BufferCache::NoteFreshRange(VAddr addr, u64 size) {
    BbStats::gpu_range_allocs.fetch_add(1, std::memory_order_relaxed);
    BbStats::gpu_range_alloc_bytes.fetch_add(size, std::memory_order_relaxed);
    if (!GuestInPlace() || WriteTracking()) {
        return; // every write is caught, or nothing is bound in place
    }
    // The GPU's old data there is dead: whole pages inside stop being GPU-modified now, so the
    // writes that follow (announced after the fact) read none of it back over themselves.
    const VAddr pages_start = Common::AlignUp(addr, u64(4096));
    const VAddr pages_end = Common::AlignDown(addr + size, u64(4096));
    if (pages_start < pages_end) {
        memory_tracker->UnmarkRegionAsGpuModified(pages_start, pages_end - pages_start);
    }
    std::scoped_lock lk{pending_assets_mutex};
    pending_assets.push_back({addr, size, true});
    assets_pending.store(true, std::memory_order_release);
}

void BufferCache::NoteCpuWriteRange(VAddr addr, u64 size) {
    if (!GuestInPlace() || size == 0) {
        return;
    }
    for (VAddr block = addr >> block_shift; block <= (addr + size - 1) >> block_shift; ++block) {
        NoteCpuWrite(block << block_shift, 0);
    }
}

void BufferCache::ProcessPendingAssets() {
    if (!assets_pending.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<PendingRange> ranges;
    {
        std::scoped_lock lk{pending_assets_mutex};
        ranges.swap(pending_assets);
        assets_pending.store(false, std::memory_order_release);
    }
    for (const auto& [addr, size, fresh] : ranges) {
        const u64 first = addr >> block_shift, end = (addr + size + block_size - 1) >> block_shift;
        if (fresh) {
            // Its old contents are dead and the next writer may be code we do not hear of: in
            // place until a loader writes it. Until the move, uploads keep the VRAM copy current.
            for (auto& [key, write] : large_writes) {
                if (addr < write.addr + write.size && write.addr < addr + size) {
                    ++write.fresh;
                }
            }
            asset_bytes.Subtract(addr, addr + size);
            gpu_written_bytes.Subtract(addr, addr + size);
            promote_candidates.Subtract(first, end);
            // What the GPU wrote there before is dead too: never copied back over what the new
            // owner writes (only the GPU's data beside it is, QueueCopyBacks/LayerDemote).
            gpu_modified_ranges.Subtract(addr, size);
            memory_tracker->UnmarkRegionAsGpuModified(addr, size);
            if (LayerMode()) {
                // Blocks whole in it start over: the GPU may keep its data there in VRAM again (CPU
                // writes still queued mark them again, LayerForgetGpuData).
                const u64 whole_first = (addr + block_size - 1) >> block_shift;
                const u64 whole_end = (addr + size) >> block_shift;
                if (whole_first < whole_end) {
                    layer_cpu_blocks.Subtract(whole_first, whole_end);
                }
            }
            for (u64 block = first; block < end; ++block) {
                const VAddr block_addr = block << block_shift;
                const VAddr from = std::max<VAddr>(addr, block_addr);
                const VAddr to = std::min<VAddr>(addr + size, block_addr + block_size);
                const bool in_vram =
                    LayerMode() ? BbLayer::GpuMemory::Get().AnyValid(block, block + 1)
                                : resident_ranges.Contains(block) && !in_place_blocks.Contains(block);
                if (in_vram) {
                    if (memory_tracker->IsRegionGpuModified(block_addr, block_size) ||
                        gpu_modified_ranges.Intersects(block_addr, block_size)) {
                        // The GPU's data beside it is only in VRAM: it goes back into the game's
                        // memory as the submission ends, then the block moves (QueueCopyBacks).
                        // An upload now would put stale bytes over that data (whole pages).
                        copy_back_blocks.Add({block, block + 1});
                        continue;
                    }
                    demotions_waiting.push_back({block, scheduler.CurrentTick(), false});
                }
                memory_tracker->MarkRegionAsCpuModified(from, to - from);
            }
            continue;
        }
        asset_bytes.Add({addr, addr + size});
        for (u64 block = first; block < end; ++block) {
            const bool in_place =
                LayerMode() ? !BbLayer::GpuMemory::Get().AnyValid(block, block + 1)
                            : in_place_blocks.Contains(block) && resident_ranges.Contains(block);
            if (in_place && VramEligible(block)) {
                promote_candidates.Add({block, block + 1});
            }
        }
    }
}

void BufferCache::NoteLateCommandWrite(VAddr addr, const void* data, u64 size) {
    if (!GuestInPlace() || WriteTracking() || size == 0) {
        return;
    }
    const auto* bytes = static_cast<const u8*>(data);
    std::scoped_lock lk{late_writes_mutex};
    late_writes.emplace_back(addr, std::vector<u8>(bytes, bytes + size));
    late_writes_pending.store(true, std::memory_order_release);
}

void BufferCache::TraceBinding(VAddr addr, u64 size, bool is_written, int kind) {
    static const u64 trace_size = [] {
        const char* env = std::getenv("BB_TRACE_SIZE");
        return env ? std::strtoull(env, nullptr, 0) : u64(0);
    }();
    // BB_TRACE_ADDR=addr,size: that range is traced from the start (with BB_TRACE_SIZE set).
    static const bool fixed_range = [this] {
        const char* env = std::getenv("BB_TRACE_ADDR");
        if (!env) {
            return false;
        }
        char* end = nullptr;
        const u64 start = std::strtoull(env, &end, 0);
        traced_ranges.emplace_back(start, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 4096);
        return true;
    }();
    if (trace_size == 0) {
        return;
    }
    if (is_written && size == trace_size &&
        std::ranges::find(traced_ranges, std::pair<VAddr, u64>{addr, size}) == traced_ranges.end()) {
        if (traced_ranges.size() >= 16) {
            traced_ranges.erase(traced_ranges.begin() + (fixed_range ? 1 : 0));
        }
        traced_ranges.emplace_back(addr, size);
    }
    const bool traced = std::ranges::any_of(traced_ranges, [&](const auto& range) {
        return addr < range.first + range.second && range.first < addr + size;
    });
    if (traced) {
        ++trace_counts[kind];
        if (!is_written) {
            trace_min = std::min(trace_min, size);
            trace_max = std::max(trace_max, size);
        }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - trace_report < std::chrono::seconds(5)) {
        return;
    }
    trace_report = now;
    std::printf("Trace %#llx-byte GPU buffers (%zu, 5 s): write in place %llu, write VRAM %llu; read "
                "in place %llu, snapshot %llu, VRAM %llu (sizes %llu-%llu); image source: in place "
                "%llu, chunk %llu, GPU data %llu, preupload %llu, staging %llu\n",
                (unsigned long long)trace_size, traced_ranges.size(),
                (unsigned long long)trace_counts[0], (unsigned long long)trace_counts[1],
                (unsigned long long)trace_counts[2], (unsigned long long)trace_counts[3],
                (unsigned long long)trace_counts[4], (unsigned long long)(trace_max ? trace_min : 0),
                (unsigned long long)trace_max, (unsigned long long)trace_counts[5],
                (unsigned long long)trace_counts[6], (unsigned long long)trace_counts[7],
                (unsigned long long)trace_counts[8], (unsigned long long)trace_counts[9]);
    trace_counts = {};
    trace_min = ~0ull;
    trace_max = 0;
}

void BufferCache::NoteLargeGpuWrite(VAddr addr, u64 size) {
    auto& write = large_writes[addr ^ (size << 40)];
    if (write.count++ == 0) {
        write.addr = addr;
        write.size = size;
        write.images = texture_cache.DescribeImagesIn(addr, size);
    }
    write.in_place = IsInPlace(addr, size);
    const auto now = std::chrono::steady_clock::now();
    if (now - large_writes_report < std::chrono::seconds(5)) {
        return;
    }
    large_writes_report = now;
    std::vector<const LargeWrite*> rows;
    for (const auto& [key, entry] : large_writes) {
        rows.push_back(&entry);
    }
    std::ranges::sort(rows, [](const auto* a, const auto* b) { return a->count > b->count; });
    std::printf("GPU-written over 64 KiB (5 s):");
    for (std::size_t i = 0; i < std::min<std::size_t>(rows.size(), 12); ++i) {
        std::printf("%s %#llx+%#llx x%llu %s fresh %llu%s", i ? ";" : "",
                    (unsigned long long)rows[i]->addr, (unsigned long long)rows[i]->size,
                    (unsigned long long)rows[i]->count, rows[i]->in_place ? "in-place" : "VRAM",
                    (unsigned long long)rows[i]->fresh, rows[i]->images.c_str());
    }
    std::printf("\n");
    large_writes.clear();
}

void BufferCache::NotePreciseUpload(VAddr addr, u64 size) {
    if (!GuestInPlace() || WriteTracking() || size == 0) {
        return;
    }
    if (LayerMode()) {
        LayerNoteCpuWrite(addr, size);
    }
    std::scoped_lock lk{late_writes_mutex};
    precise_uploads.emplace_back(addr, size);
    late_writes_pending.store(true, std::memory_order_release);
}

void BufferCache::ProcessLateWrites() {
    if (!late_writes_pending.load(std::memory_order_acquire)) {
        return;
    }
    std::vector<std::pair<VAddr, u64>> uploads;
    std::vector<std::pair<VAddr, std::vector<u8>>> writes;
    {
        std::scoped_lock lk{late_writes_mutex};
        writes.swap(late_writes);
        uploads.swap(precise_uploads);
        late_writes_pending.store(false, std::memory_order_release);
    }
    for (const auto& [addr, bytes] : writes) {
        const u64 size = bytes.size();
        const u64 first = addr >> block_shift, last = (addr + size - 1) >> block_shift;
        if (((addr | size) & 3) != 0 || !resident_ranges.Contains(first, last + 1) ||
            in_place_blocks.Overlaps(first, last + 1)) {
            continue; // the GPU reads the game's memory there (or nothing yet)
        }
        const auto* arena = GetArena(first, last);
        runtime.UpdateBuffer(arena, arena->Offset(addr), bytes);
        PageGeneration::Bump(addr, size);
        BbStats::late_vram_writes.fetch_add(1, std::memory_order_relaxed);
    }
    // CPU bytes next to GPU data in VRAM: copied by the GPU from the game's memory, block by
    // block (a VRAM block's guest memory is one contiguous run of a chunk).
    for (const auto& [addr, size] : uploads) {
        const VAddr end = addr + size;
        for (VAddr at = addr; at < end;) {
            const u64 block = at >> block_shift;
            const VAddr to = std::min<VAddr>(end, (block + 1) << block_shift);
            u64 phys = 0;
            uintptr_t mapping_end = 0;
            const BbGuestMemory::Chunk* chunk = nullptr;
            if (resident_ranges.Contains(block) && !in_place_blocks.Contains(block) &&
                runtime_memory_direct_phys(at, &phys, &mapping_end) && to <= mapping_end &&
                (chunk = BbGuestMemory::Find(phys)) != nullptr &&
                phys + (to - at) <= chunk->phys + chunk->size) {
                const auto* arena = GetArena(block, block);
                const vk::BufferCopy copy{phys - chunk->phys, at - arena->cpu_addr, to - at};
                runtime.CopyFromGuestChunk(chunk->buffer, arena, std::span{&copy, 1});
                PageGeneration::Bump(at, to - at);
                BbStats::late_vram_writes.fetch_add(1, std::memory_order_relaxed);
            }
            at = to;
        }
    }
}

std::optional<std::pair<const Buffer*, u64>> BufferCache::ShadowCopy(VAddr addr, u64 size) {
    static const bool enabled = [] {
        const char* env = std::getenv("BB_SHADOWS");
        return env && env[0] == '1';
    }();
    constexpr u64 MaxShadow = 4_MB, ShadowRing = 128_MB;
    // A GPU write there not done yet: the copy (through the chunk's own buffer) would not wait
    // for it; the arena is read instead.
    if (!enabled || !GarlicInVram() || WriteTracking() || size > MaxShadow ||
        IsRegionGpuModified(addr, size)) {
        return std::nullopt;
    }
    if (const u64 tick = scheduler.CurrentTick(); tick != shadow_tick) {
        shadows.clear();
        shadow_tick = tick;
    }
    for (const auto& shadow : shadows) {
        if (shadow.addr == addr && shadow.size == size) {
            return std::pair<const Buffer*, u64>{shadow_buffer.get(), shadow.offset};
        }
    }
    const auto source = GuestChunkSource(addr, size);
    if (!source) {
        return std::nullopt;
    }
    if (!shadow_buffer) {
        shadow_buffer = std::make_unique<StreamBuffer>(instance, scheduler, MemoryType::DeviceLocal,
                                                       ShadowRing);
    }
    const auto offset = shadow_buffer->Reserve(size, instance.StorageMinAlignment());
    if (!offset) {
        return std::nullopt;
    }
    const vk::BufferCopy copy{source->second, *offset, size};
    runtime.CopyBuffer(source->first, shadow_buffer.get(), std::span{&copy, 1});
    shadows.push_back({addr, size, *offset});
    BbStats::shadow_copies.fetch_add(1, std::memory_order_relaxed);
    BbStats::shadow_bytes.fetch_add(size, std::memory_order_relaxed);
    return std::pair<const Buffer*, u64>{shadow_buffer.get(), *offset};
}

void BufferCache::DropShadows(VAddr addr, u64 size) {
    std::erase_if(shadows, [&](const Shadow& shadow) {
        return addr < shadow.addr + shadow.size && shadow.addr < addr + size;
    });
}

bool BufferCache::UpdateGpuWritten(VAddr addr, std::span<const u8> data) {
    const u64 size = data.size();
    if (!GuestInPlace() || WriteTracking() || size == 0 || ((addr | size) & 3) != 0 ||
        IsAnyInPlace(addr, size) || !memory_tracker->IsRegionGpuModified(addr, size)) {
        return false;
    }
    const u64 first = addr >> block_shift, last = (addr + size - 1) >> block_shift;
    if (!resident_ranges.Contains(first, last + 1)) {
        return false;
    }
    const auto* arena = GetArena(first, last);
    runtime.UpdateBuffer(arena, arena->Offset(addr), data);
    PageGeneration::Bump(addr, size);
    BbStats::gpu_data_updates.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void BufferCache::NoteGpuWrite(VAddr addr, u64 size) {
    if (size == 0 || gpu_written_bytes.Contains(addr, addr + size)) {
        return;
    }
    // Only what the GPU writes regularly (in 3 frames of 60) is its data, like a default heap: a
    // buffer the GPU writes only now and then stays in place, where writes by the CPU are seen
    // (0x104ff30000, 192 KiB, written by the GPU every few seconds: in VRAM the picture smeared
    // while moving).
    constexpr u32 Frames = 3, Window = 60;
    const u32 frame = static_cast<u32>(BbStats::frame_number.load(std::memory_order_relaxed));
    auto& [last, frames] = gpu_write_frames[addr ^ (size << 40)];
    if (last != frame || frames == 0) {
        frames = frame - last > Window ? 1 : frames + 1;
        last = frame;
    }
    if (frames < Frames) {
        if (gpu_write_frames.size() > 65536) {
            std::erase_if(gpu_write_frames,
                          [frame](const auto& entry) { return frame - entry.second.first > Window; });
        }
        return;
    }
    gpu_written_bytes.Add({addr, addr + size});
    // Blocks the GPU already writes in place move to VRAM once they are all known data.
    for (u64 block = addr >> block_shift; block <= (addr + size - 1) >> block_shift; ++block) {
        const bool in_place =
            LayerMode() ? !BbLayer::GpuMemory::Get().AnyValid(block, block + 1)
                        : in_place_blocks.Contains(block) && resident_ranges.Contains(block);
        if (in_place && VramEligible(block)) {
            promote_candidates.Add({block, block + 1});
        }
    }
}

void BufferCache::QueueCopyBacks(u64 submitted) {
    if (copy_back_blocks.Empty() || non_sparse_arenas) {
        return;
    }
    if (LayerMode()) {
        // GPU data in mirrors back into the game's memory, then in place.
        for (const auto& range : copy_back_blocks) {
            LayerDemote(range.start, range.end, true, 4);
        }
        copy_back_blocks.Clear();
        return;
    }
    std::vector<u64> blocks;
    for (const auto& range : copy_back_blocks) {
        for (u64 block = range.start; block < range.end; ++block) {
            blocks.push_back(block);
        }
    }
    copy_back_blocks.Clear();
    bool moved = false;
    for (const u64 block : blocks) {
        const VAddr address = block << block_shift;
        u64 phys = 0;
        uintptr_t mapping_end = 0;
        const BbGuestMemory::Chunk* chunk = nullptr;
        if (!resident_ranges.Contains(block) || in_place_blocks.Contains(block) ||
            !runtime_memory_direct_phys(address, &phys, &mapping_end) ||
            (phys & (block_size - 1)) != 0 || mapping_end - address < block_size ||
            (chunk = BbGuestMemory::Find(phys)) == nullptr ||
            !address_space[block >> blocks_per_arena_page_shift]) {
            continue;
        }
        const auto source = GuestChunkSource(address, block_size);
        if (!source) {
            continue;
        }
        // What the GPU wrote there since the block was handed out (not the bytes handed out
        // again: the CPU may be writing them now), copied at the end of this submission.
        const auto* arena = GetArena(block, block);
        boost::container::small_vector<vk::BufferCopy, 8> copies;
        gpu_written_bytes.ForEachInRange(address, address + block_size, [&](const Interval& iv) {
            const VAddr from = std::max<VAddr>(iv.start, address);
            const VAddr to = std::min<VAddr>(iv.end, address + block_size);
            if (from < to) {
                copies.push_back({arena->Offset(from), source->second + (from - address), to - from});
            }
        });
        if (!copies.empty()) {
            runtime.CopyBuffer(arena, source->first, copies);
        }
        // Then in place from the next submission on (as ProcessDemotions).
        if (const auto old = resident_ranges.Find(block); old != resident_ranges.end()) {
            ReleaseResidencySlot(old->memory, (old->offset + (block - old->start)) << block_shift);
        }
        Backing backing;
        backing.start = block;
        backing.end = block + 1;
        backing.memory = chunk->memory;
        backing.offset = (phys - chunk->phys) >> block_shift;
        resident_ranges.Subtract(block, block + 1);
        resident_ranges.Add(backing);
        in_place_blocks.Add({block, block + 1});
        for (const auto& covering : arenas) {
            if (covering.cpu_addr <= address && address - covering.cpu_addr < covering.size_bytes) {
                BindsForArena(&covering)->binds.emplace_back(vk::SparseMemoryBind{
                    .resourceOffset = address - covering.cpu_addr,
                    .size = block_size,
                    .memory = chunk->memory,
                    .memoryOffset = backing.offset << block_shift,
                });
            }
        }
        memory_tracker->UnmarkRegionAsGpuModified(address, block_size);
        gpu_modified_ranges.Subtract(address, block_size);
        memory_tracker->MarkRegionAsCpuModified(address, block_size);
        BbStats::copied_back_blocks.fetch_add(1, std::memory_order_relaxed);
        moved = true;
    }
    if (moved) {
        bind_wait_tick = std::max(bind_wait_tick, submitted);
    }
}

namespace {
// bbport BB_VRAM_ACCESS_TRAP=1 (diagnostics): blocks moved to VRAM are closed to the CPU
// (PROT_NONE); the first CPU access to each is recorded (code site, read or write) and the block
// opened again. Finds CPU readers of data the GPU writes in VRAM, where the CPU sees a stale copy.
struct VramTrap {
    std::atomic<u64> address{0}, rip{0}, caller{0};
    std::atomic<bool> write{false};
};
std::array<VramTrap, 256> vram_traps;
std::atomic<u32> vram_trap_count{0}, vram_trap_reported{0};
std::mutex vram_trapped_mutex;
std::unordered_map<u64, u64> vram_trapped; // block address -> block size
u64 vram_trap_block_size = 0;
// BB_VRAM_TRAP_RANGE=addr,size: only blocks over that range, re-armed for every packet, every
// access counted by site.
std::pair<u64, u64> VramTrapRange() {
    static const std::pair<u64, u64> range = [] {
        const char* env = std::getenv("BB_VRAM_TRAP_RANGE");
        if (!env) {
            return std::pair<u64, u64>{0, 0};
        }
        char* end = nullptr;
        const u64 addr = std::strtoull(env, &end, 0);
        return std::pair<u64, u64>{addr, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 0};
    }();
    return range;
}
struct SiteCount {
    std::atomic<u64> key{0}, count{0}, caller{0};
};
std::array<SiteCount, 128> vram_trap_sites;
std::vector<u64> vram_rearm;

bool VramTrapsEnabled() {
    static const bool enabled = std::getenv("BB_VRAM_ACCESS_TRAP") != nullptr;
    return enabled;
}

bool VramTrapHandler(void* context, void* fault_address) {
    const u64 address = reinterpret_cast<u64>(fault_address);
    const u64 block = vram_trap_block_size ? address & ~(vram_trap_block_size - 1) : 0;
    {
        std::scoped_lock lk{vram_trapped_mutex};
        if (!vram_trapped.erase(block)) {
            return false;
        }
    }
    // bbport: the faulting code and stack (only to name the trap site; under FEX on AArch64 the
    // code is the JIT's, named "host").
#if defined(__x86_64__)
    const auto* g = static_cast<const ucontext_t*>(context)->uc_mcontext.gregs;
    const u64 rip = u64(g[REG_RIP]);
    const auto* stack = reinterpret_cast<const u64*>(g[REG_RSP]);
#elif defined(__aarch64__)
    const auto& mc = static_cast<const ucontext_t*>(context)->uc_mcontext;
    const u64 rip = u64(mc.pc);
    const auto* stack = reinterpret_cast<const u64*>(mc.sp);
#endif
    constexpr u64 Image = 0x800000000ull, ImageEnd = 0x810000000ull;
    u64 caller = 0;
    for (u32 i = 0; i < 48; ++i) {
        if (stack[i] >= Image && stack[i] < ImageEnd) {
            caller = stack[i] - Image;
            break;
        }
    }
    const bool write = Common::IsWriteError(context);
    const u64 site = (rip >= Image && rip < ImageEnd ? rip - Image : rip | (1ull << 63)) ^
                     (write ? 1ull << 62 : 0);
    if (VramTrapRange().second) {
        // Counted by site; the block is closed again at the next packet.
        for (u32 i = 0, slot = u32((site * 0x9E3779B97F4A7C15ull) >> 57); i < vram_trap_sites.size();
             ++i) {
            auto& entry = vram_trap_sites[(slot + i) % vram_trap_sites.size()];
            u64 expected = 0;
            if (entry.key.load() == site || entry.key.compare_exchange_strong(expected, site)) {
                entry.count.fetch_add(1);
                entry.caller = caller;
                break;
            }
        }
        std::scoped_lock lk{vram_trapped_mutex};
        vram_rearm.push_back(block);
    } else {
        const u32 slot = vram_trap_count.fetch_add(1);
        if (slot < vram_traps.size()) {
            auto& trap = vram_traps[slot];
            trap.rip = site & ~(1ull << 62);
            trap.caller = caller;
            trap.write = write;
            trap.address = address;
        }
    }
    mprotect(reinterpret_cast<void*>(block), vram_trap_block_size, PROT_READ | PROT_WRITE);
    return true;
}

std::string VramTrapSiteName(u64 rip) {
    if (!(rip >> 63)) {
        return fmt::format("+{:#x}", rip);
    }
    Dl_info info{};
    const u64 address = rip & ~(1ull << 63);
    dladdr(reinterpret_cast<void*>(address), &info);
    const char* name = info.dli_fname ? std::strrchr(info.dli_fname, '/') : nullptr;
    return fmt::format("host {}+{:#x}", name ? name + 1 : "?",
                       address - reinterpret_cast<u64>(info.dli_fbase));
}

void ReportVramTraps() {
    if (VramTrapRange().second) {
        // Re-arm the blocks touched since the last packet.
        std::vector<u64> blocks;
        {
            std::scoped_lock lk{vram_trapped_mutex};
            blocks.swap(vram_rearm);
            for (const u64 block : blocks) {
                vram_trapped[block] = vram_trap_block_size;
            }
        }
        for (const u64 block : blocks) {
            mprotect(reinterpret_cast<void*>(block), vram_trap_block_size, PROT_NONE);
        }
        static auto last = std::chrono::steady_clock::now();
        if (std::chrono::steady_clock::now() - last < std::chrono::seconds(3)) {
            return;
        }
        last = std::chrono::steady_clock::now();
        std::string line;
        for (auto& entry : vram_trap_sites) {
            const u64 key = entry.key.load(), count = entry.count.exchange(0);
            if (key && count) {
                line += fmt::format(" {} {} x{} (guest caller +{:#x});",
                                    key & (1ull << 62) ? "write" : "read",
                                    VramTrapSiteName(key & ~(1ull << 62)), count,
                                    entry.caller.load());
            }
        }
        std::printf("VRAM trap sites (3 s):%s\n", line.c_str());
        return;
    }
    const u32 count = std::min<u32>(vram_trap_count.load(), vram_traps.size());
    for (u32 i = vram_trap_reported.load(); i < count; ++i) {
        const auto& trap = vram_traps[i];
        std::printf("VRAM trap: CPU %s at %#llx by %s (guest caller +%#llx)\n",
                    trap.write ? "write" : "read", (unsigned long long)trap.address.load(),
                    VramTrapSiteName(trap.rip.load()).c_str(),
                    (unsigned long long)trap.caller.load());
    }
    vram_trap_reported = count;
}
} // namespace

void BufferCache::ReportInPlaceBlocks() {
    // BB_RESIDENCY_REPORT=<file>: when the file appears (checked once a second), the blocks bound
    // in place that were used in the last seconds, and why they have no VRAM copy.
    static const char* const trigger = std::getenv("BB_RESIDENCY_REPORT");
    static s64 checked = -1;
    const s64 now = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (!trigger || now == checked) {
        return;
    }
    checked = now;
    if (access(trigger, F_OK) != 0) {
        return;
    }
    unlink(trigger);
    u64 used = 0, idle = 0, dynamic = 0, unknown = 0, eligible = 0, candidates = 0, whole = 0;
    std::map<int, u64> unknown_by_type;
    std::vector<std::pair<u64, u64>> samples; // block address, unknown bytes
    for (const auto& range : in_place_blocks) {
        for (u64 block = range.start; block < range.end; ++block) {
            const VAddr address = block << block_shift;
            const u64 group = address >> USE_GROUP_BITS;
            if (group >= group_use.size() || now - s64(group_use[group]) > 2) {
                ++idle;
                continue;
            }
            ++used;
            if (dynamic_blocks.Contains(block)) {
                ++dynamic;
                continue;
            }
            u64 missing = 0;
            asset_bytes.ForEachGap(address, address + block_size, [&](u64 start, u64 end) {
                gpu_written_bytes.ForEachGap(start, end, [&](u64 s, u64 e) { missing += e - s; });
            });
            if (missing == 0) {
                ++eligible;
                candidates += promote_candidates.Contains(block);
                continue;
            }
            ++unknown;
            whole += missing == block_size;
            int prot = 0, type = -1;
            uintptr_t vma_end = 0;
            runtime_memory_vma_info(address, &prot, &type, &vma_end);
            ++unknown_by_type[type];
            if (samples.size() < 16) {
                samples.emplace_back(address, missing);
            }
        }
    }
    const auto mib = [&](u64 blocks) { return (unsigned long long)((blocks * block_size) >> 20); };
    std::printf("Residency report: blocks of %u KiB bound in place: %llu MiB used in the last 2 s, "
                "%llu MiB idle; of the used: %llu MiB dynamic (CPU-written), %llu MiB with bytes "
                "nobody announced (%llu MiB entirely), %llu MiB eligible (%llu MiB queued)\n",
                block_size >> 10, mib(used), mib(idle), mib(dynamic), mib(unknown), mib(whole),
                mib(eligible), mib(candidates));
    for (const auto& [type, count] : unknown_by_type) {
        std::printf("Residency report: unannounced bytes, memory type %d: %llu MiB\n", type,
                    mib(count));
    }
    for (const auto& [address, missing] : samples) {
        std::printf("Residency report:   block 0x%llx: %llu KiB unannounced\n",
                    (unsigned long long)address, (unsigned long long)(missing >> 10));
    }
}

void BufferCache::QueuePromotions(u64 submitted) {
    if (VramTrapsEnabled()) {
        ReportVramTraps();
    }
    // bbport BB_LAYER_MEMORY: mirrors replaced by bigger ones go as soon as the GPU is past them,
    // not once a second (LayerMaintain): loading a level replaced hundreds within a second.
    if (LayerMode() && !layer_retired.empty()) {
        std::erase_if(layer_retired, [&](const auto& retired) {
            return scheduler.GetWorkSemaphore()->IsFree(retired.second);
        });
    }
    ReportInPlaceBlocks();
    if (promote_candidates.Empty() || non_sparse_arenas) {
        return;
    }
    if (VramPromotionsPaused()) {
        return;
    }
    std::vector<u64> blocks;
    for (const auto& range : promote_candidates) {
        for (u64 block = range.start; block < range.end; ++block) {
            blocks.push_back(block);
        }
    }
    promote_candidates.Clear();
    if (LayerMode()) {
        LayerPromote(blocks); // mirrors in VRAM (buffer_cache_layer.cpp)
        return;
    }
    u64 moved = 0;
    for (const u64 block : blocks) {
        const VAddr address = block << block_shift;
        // What the GPU wrote in place is in the game's memory: the copy is filled from there.
        if (!in_place_blocks.Contains(block) || !resident_ranges.Contains(block) ||
            !VramEligible(block)) {
            continue;
        }
        memory_tracker->UnmarkRegionAsGpuModified(address, block_size);
        gpu_modified_ranges.Subtract(address, block_size);
        const auto [memory, offset] = AllocateResidency(block_size);
        Backing backing;
        backing.start = block;
        backing.end = block + 1;
        backing.memory = memory;
        backing.offset = offset >> block_shift;
        resident_ranges.Subtract(block, block + 1);
        resident_ranges.Add(backing);
        in_place_blocks.Subtract(block, block + 1);
        // Every arena over it (as ProcessDemotions). The commands recorded so far read it in place;
        // the bind waits for them, and the next submission fills the VRAM copy before reading it.
        for (const auto& arena : arenas) {
            if (arena.cpu_addr <= address && address - arena.cpu_addr < arena.size_bytes) {
                BindsForArena(&arena)->binds.emplace_back(vk::SparseMemoryBind{
                    .resourceOffset = address - arena.cpu_addr,
                    .size = block_size,
                    .memory = memory,
                    .memoryOffset = offset,
                });
            }
        }
        memory_tracker->MarkRegionAsCpuModified(address, block_size);
        moved += block_size;
        const auto trap_range = VramTrapRange();
        if (VramTrapsEnabled() &&
            (trap_range.second ? address < trap_range.first + trap_range.second &&
                                     trap_range.first < address + block_size
                               : gpu_written_bytes.Overlaps(address, address + block_size))) {
            static const bool registered = [] {
                Core::Signals::Instance()->RegisterAccessViolationHandler(VramTrapHandler, 0);
                return true;
            }();
            vram_trap_block_size = block_size;
            std::scoped_lock lk{vram_trapped_mutex};
            vram_trapped[address] = block_size;
            mprotect(reinterpret_cast<void*>(address), block_size, PROT_NONE);
        }
    }
    if (moved == 0) {
        return;
    }
    bind_wait_tick = std::max(bind_wait_tick, submitted);
    if (((promoted_bytes + moved) >> 20) != (promoted_bytes >> 20)) {
        std::printf("Guest memory: %llu MiB of loaded blocks moved from in place to VRAM\n",
                    (unsigned long long)((promoted_bytes + moved) >> 20));
    }
    promoted_bytes += moved;
}

void BufferCache::UnmapInPlace(VAddr addr, u64 size) {
    // bbport BB_UMA: copy mode (GuestInPlace() is false): nothing in the arena is the game's memory.
    if (!GuestInPlace() || size == 0) {
        return;
    }
    std::scoped_lock lk{pending_unmaps_mutex};
    pending_unmaps.emplace_back(addr, size);
    unmaps_pending.store(true, std::memory_order_release);
}

void BufferCache::Maintain() {
    maintained_epoch = packet_epoch;
    if (VramTrapsEnabled()) {
        ReportVramTraps();
    }
    ProcessPendingUnmaps();
    ProcessIdleBlocks();
    ProcessDemotions();
    ProcessPendingAssets();
    ProcessLateWrites();
    if (BbUma::VerifyEnabled()) {
        // bbport BB_UMA_VERIFY: bindings whose submission has completed are hashed again.
        BbUma::VerifyProcess(
            [](void* cache, u64 tick) {
                return static_cast<BufferCache*>(cache)->scheduler.GetWorkSemaphore()->IsFree(tick);
            },
            this);
    }
}

void BufferCache::ProcessPendingUnmaps() {
    if (!unmaps_pending.load(std::memory_order_acquire) || (non_sparse_arenas && !LayerMode())) {
        return;
    }
    std::vector<std::pair<VAddr, u64>> unmaps;
    {
        std::scoped_lock lk{pending_unmaps_mutex};
        unmaps.swap(pending_unmaps);
        unmaps_pending.store(false, std::memory_order_release);
    }
    // The blocks bound to memory the game no longer maps there: unbound, and bound again (to
    // whatever is mapped then) when next used. Partly unmapped blocks go too.
    for (const auto& [addr, size] : unmaps) {
        const u64 first = addr >> block_shift, end = (addr + size + block_size - 1) >> block_shift;
        IntervalList<> unbind;
        if (LayerMode()) {
            LayerDemote(first, end, false, 5); // the memory there is gone: no copy back
            LayerRepublish(first, end);        // paged bindings read zero there now
            layer_published.Subtract(first, end);
            ++layer_generation; // the mapping changed: memoized resolutions (LayerBind) go
        }
        asset_bytes.Subtract(first << block_shift, end << block_shift);
        gpu_written_bytes.Subtract(first << block_shift, end << block_shift);
        copy_back_blocks.Subtract(first, end);
        promote_candidates.Subtract(first, end);
        idle_demoted.Subtract(first, end);
        // Arenas that own their memory (unified memory) have no chunk bindings to undo.
        if (!non_sparse_arenas) in_place_blocks.ForEachInRange(first, end, [&](const Interval& iv) {
            unbind.Add({std::max(first, iv.start), std::min(end, iv.end)});
        });
        for (const auto& range : unbind) {
            const VAddr from = range.start << block_shift, to = range.end << block_shift;
            for (const auto& arena : arenas) {
                const VAddr a = std::max<VAddr>(from, arena.cpu_addr);
                const VAddr b = std::min<VAddr>(to, arena.cpu_addr + arena.size_bytes);
                if (a < b) {
                    BindsForArena(&arena)->binds.emplace_back(vk::SparseMemoryBind{
                        .resourceOffset = a - arena.cpu_addr,
                        .size = b - a,
                        .memory = {},
                        .memoryOffset = 0,
                    });
                }
            }
            resident_ranges.Subtract(range.start, range.end);
            in_place_blocks.Subtract(range.start, range.end);
            asset_bytes.Subtract(range.start << block_shift, range.end << block_shift);
            gpu_written_bytes.Subtract(range.start << block_shift, range.end << block_shift);
            promote_candidates.Subtract(range.start, range.end);
        }
        // bbport: blocks wholly unmapped that have a VRAM copy leave VRAM too (their slots go
        // to the next blocks moved there; uploaded again if mapped and used).
        for (u64 block = (addr + block_size - 1) >> block_shift; block < (addr + size) >> block_shift;
             ++block) {
            EvictVramBlock(block);
        }
    }
}

bool BufferCache::IsInPlace(VAddr addr, u64 size) const {
    // bbport BB_UMA: false (GuestInPlace() is false): the arena never binds shared granules; bindings
    // through a granule's own buffer are UmaDirect's (IsAnyInPlace answers "shared" there).
    if (!GuestInPlace() || size == 0) {
        return false;
    }
    if (LayerMode()) {
        return BbLayer::GpuMemory::Get().Resolve(addr, size).kind ==
               BbLayer::Resolution::Kind::InPlace;
    }
    const u64 first = addr >> block_shift, last = (addr + size - 1) >> block_shift;
    // bbport: asked for every binding; the answer holds while the residency is unchanged.
    thread_local std::array<ResidencyMemo, 256> in_place_memo{};
    auto& memo = in_place_memo[first & (in_place_memo.size() - 1)];
    const u64 generation = ResidencyGeneration();
    if (memo.first != first || memo.last != last || memo.generation != generation) {
        memo = {first, last, generation, false, in_place_blocks.Contains(first, last + 1)};
    }
    return memo.in_place;
}

bool BufferCache::SynchronizeMemory(const Buffer* arena, VAddr device_addr, u32 size,
                                    bool is_written, bool is_texel_buffer) {
    boost::container::small_vector<std::pair<vk::Buffer, vk::BufferCopy>, 4> chunk_copies;
    // bbport BB_GUEST_IN_PLACE: the arena is the game's memory there: nothing to upload, no
    // write tracking, and GPU writes need no readback. Images aliasing it still sync.
    if (!LayerMode() && IsInPlace(device_addr, size)) {
        return is_texel_buffer && !is_written &&
               SynchronizeMemoryFromImage(arena, arena->Offset(device_addr), device_addr, size);
    }
    // Partly in place: only the parts in VRAM are synced. An upload over a block in place would
    // write an older copy of the game's memory back into it after the game wrote it again.
    if (GuestInPlace() && in_place_blocks.Overlaps(device_addr >> block_shift,
                                                  ((device_addr + size - 1) >> block_shift) + 1)) {
        const VAddr end = device_addr + size;
        bool image = false;
        in_place_blocks.ForEachGap(
            device_addr >> block_shift, ((end - 1) >> block_shift) + 1, [&](u64 first, u64 last) {
                const VAddr from = std::max<VAddr>(device_addr, first << block_shift);
                const VAddr to = std::min<VAddr>(end, last << block_shift);
                if (from < to) {
                    image |= SynchronizeMemory(arena, from, static_cast<u32>(to - from),
                                               is_written, is_texel_buffer);
                }
            });
        return image;
    }
    boost::container::small_vector<vk::BufferCopy, 4> copies;
    size_t total_size_bytes{};
    const Buffer* src_buffer{};
    memory_tracker->ForEachUploadRange(
        device_addr, size, is_written,
        [&](u64 addr, u64 size) {
            copies.emplace_back(total_size_bytes, addr, size);
            total_size_bytes += size;
        },
        [&] {
            // bbport (BB_GPU_WRITE_TWINS): bytes whose guest copy still matches its twin keep the
            // GPU's data in the arena; twin bytes the guest wrote since are uploaded and no
            // longer GPU-modified.
            if (TwinsEnabled() && !copies.empty()) {
                std::scoped_lock lk{twins_mutex};
                if (!twins.empty()) {
                    boost::container::small_vector<vk::BufferCopy, 4> kept;
                    boost::container::small_vector<std::pair<VAddr, VAddr>, 4> changed;
                    u64 offset = 0;
                    for (const auto& copy : copies) {
                        ForEachTwinRun(copy.dstOffset, copy.dstOffset + copy.size,
                                       [&](VAddr from, VAddr to, TwinRun run) {
                                           if (run == TwinRun::Unchanged) {
                                               twin_kept_bytes.fetch_add(to - from);
                                               return;
                                           }
                                           if (run == TwinRun::Changed) {
                                               twin_guest_bytes.fetch_add(to - from);
                                               gpu_modified_ranges.Subtract(from, to - from);
                                               changed.emplace_back(from, to);
                                           }
                                           kept.push_back({offset, from, to - from});
                                           offset += to - from;
                                       });
                    }
                    // Changed parts are uploaded now: their twins are done.
                    for (const auto& [from, to] : changed) {
                        EraseTwins(from, to);
                    }
                    copies.assign(kept.begin(), kept.end());
                    total_size_bytes = offset;
                }
            }
            // bbport BB_GUEST_IN_PLACE: what lies in a guest memory chunk is copied by the GPU
            // straight from it (no CPU copy into staging); the rest goes through staging.
            if (GuestInPlace() && ChunkUploads() && !copies.empty()) {
                boost::container::small_vector<vk::BufferCopy, 4> staged;
                u64 staged_bytes = 0;
                for (const auto& copy : copies) {
                    const VAddr address = copy.dstOffset;
                    u64 phys = 0;
                    uintptr_t mapping_end = 0;
                    const BbGuestMemory::Chunk* chunk = nullptr;
                    if (runtime_memory_direct_phys(address, &phys, &mapping_end) &&
                        address + copy.size <= mapping_end &&
                        (chunk = BbGuestMemory::Find(phys)) != nullptr &&
                        phys + copy.size <= chunk->phys + chunk->size) {
                        chunk_copies.push_back({chunk->buffer,
                                                {phys - chunk->phys, address - arena->cpu_addr,
                                                 copy.size}});
                        continue;
                    }
                    staged.push_back({staged_bytes, copy.dstOffset, copy.size});
                    staged_bytes += copy.size;
                }
                copies.assign(staged.begin(), staged.end());
                total_size_bytes = staged_bytes;
            }
            src_buffer = UploadCopies(arena, copies, total_size_bytes);
        });

    if (src_buffer) {
        runtime.CopyBuffer(src_buffer, arena, copies);
    }
    for (const auto& [chunk_buffer, copy] : chunk_copies) {
        BbStats::buffer_upload_bytes.fetch_add(copy.size, std::memory_order_relaxed);
        // bbport BB_LAYER_MEMORY: the GPU writes the game's memory too (through the chunk's
        // buffer wrapper): a copy from it waits for those writes like any buffer copy.
        if (LayerMode()) {
            const VAddr address = arena->cpu_addr + copy.dstOffset;
            if (const auto source = LayerInPlace(address, copy.size)) {
                const vk::BufferCopy wrapped{source->second, copy.dstOffset, copy.size};
                runtime.CopyBuffer(source->first, arena, std::span{&wrapped, 1});
                continue;
            }
        }
        runtime.CopyFromGuestChunk(chunk_buffer, arena, std::span{&copy, 1});
    }
    if (is_texel_buffer && !is_written) {
        return SynchronizeMemoryFromImage(arena, arena->Offset(device_addr), device_addr, size);
    }
    return false;
}

const Buffer* BufferCache::UploadCopies(const Buffer* arena, std::span<vk::BufferCopy> copies,
                                        size_t total_size_bytes) {
    if (copies.empty()) {
        return nullptr;
    }
    BbStats::buffer_upload_bytes.fetch_add(total_size_bytes, std::memory_order_relaxed);
    // bbport BB_TEX_HOME: the sources (dstOffset: guest addresses here) are read on the copy threads.
    if (BbTexHome::Active()) {
        for (const auto& copy : copies) {
            BbTexHome::BeforeAccess(copy.dstOffset, copy.size);
        }
    }
    const auto staging = staging_pool.Request(total_size_bytes, MemoryType::HostUncached);
    // bbport: the guest memory is copied into staging on the copy threads, started now in
    // groups of about 1 MiB; submission and guest-visible fences wait for them
    // (Scheduler::WaitHostCopies).
    if (!BbToggle::Disabled(BbToggle::DeferredUploads) && total_size_bytes < 1_MB) {
        // Small uploads join the calling thread's batch.
        for (auto& copy : copies) {
            SmallGuestCopy({
                .run = &RunGuestCopy,
                .context = this,
                .source = copy.dstOffset,
                .destination = reinterpret_cast<u64>(staging.mapped + copy.srcOffset),
                .size = copy.size,
                .extra = reinterpret_cast<u64>(staging.buffer),
            });
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
        }
        return staging.buffer;
    }
    if (!BbToggle::Disabled(BbToggle::DeferredUploads)) {
        struct HostCopy {
            VAddr source;
            u8* destination;
            u64 size;
        };
        using Group = boost::container::small_vector<HostCopy, 8>;
        auto group = std::make_shared<Group>();
        u64 group_bytes = 0;
        const auto launch = [&] {
            BbCopy::Async([group, memory = memory, staging] {
                for (const auto& copy : *group) {
                    memory->CopySparseMemory(copy.source, copy.destination, copy.size);
                }
                staging.Flush();
            });
            for (const auto& copy : *group) {
                scheduler.NoteHostCopySource(copy.source, copy.size);
            }
        };
        for (auto& copy : copies) {
            group->push_back({copy.dstOffset, staging.mapped + copy.srcOffset, copy.size});
            group_bytes += copy.size;
            copy.srcOffset += staging.offset;
            copy.dstOffset -= arena->cpu_addr;
            if (group_bytes >= 1_MB) {
                launch();
                group = std::make_shared<Group>();
                group_bytes = 0;
            }
        }
        if (!group->empty()) {
            launch();
        }
        return staging.buffer;
    }
    const auto copy = [&](std::size_t i) {
        memory->CopySparseMemory(copies[i].dstOffset, staging.mapped + copies[i].srcOffset,
                                 copies[i].size);
    };
    if (total_size_bytes >= 2_MB && copies.size() > 1) {
        BbCopy::ParallelFor(copies.size(), copy);
    } else {
        for (std::size_t i = 0; i < copies.size(); ++i) {
            copy(i);
        }
    }
    for (auto& copy : copies) {
        copy.srcOffset += staging.offset;
        copy.dstOffset -= arena->cpu_addr;
    }
    staging.Flush();
    return staging.buffer;
}

bool BufferCache::SynchronizeMemoryFromImage(const Buffer* arena, u64 arena_offset,
                                             VAddr device_addr, u32 size) {
    // bbport BB_UMA: the target lies over a shared granule: the image's data goes into the arena's
    // copy (copy mode), which reads of it then use (GPU data there keeps direct bindings away only
    // while it is tracked as such); counted so the memory split shows how often.
    const auto note_uma_write = [&] {
        if (UmaActive() && UmaAnyShared(device_addr, size)) {
            BbUma::counters.image_writes.fetch_add(1, std::memory_order_relaxed);
        }
    };
    if (auto type = texture_cache.IsMeta(device_addr)) {
        if (*type == TextureCache::MetaType::HTile) {
            static constexpr u32 ZmaskUncompressed = 0xf;
            note_uma_write();
            runtime.FillBuffer(arena, arena_offset, size, ZmaskUncompressed);
            return true;
        } else {
            LOG_WARNING(Render_Vulkan, "Unhandled metadata type {}", magic_enum::enum_name(*type));
        }
    }
    // bbport: most texel buffers alias no image; remember misses until images change.
    const u64 generation = texture_cache.RegistryGeneration();
    auto& miss = image_miss_cache[((device_addr >> 6) ^ size * 0x9E3779B1u) % image_miss_cache.size()];
    if (miss.address == device_addr && miss.size == size && miss.generation == generation &&
        !BbToggle::Disabled(BbToggle::TextureBindingMemo)) {
        return false;
    }
    const ImageId image_id = texture_cache.FindImageFromRange(device_addr, size);
    if (!image_id) {
        miss = {device_addr, size, generation};
        return false;
    }
    // bbport: the lookups above only read what the texture binding helper leaves alone; the
    // copy below changes image state, so the helper finishes first.
    runtime.BeforeImageAccess();
    Image& image = texture_cache.GetImage(image_id);
    ASSERT_MSG(device_addr == image.info.guest_address,
               "Texel buffer aliases image subresources {:x} : {:x}", device_addr,
               image.info.guest_address);
    boost::container::small_vector<vk::BufferImageCopy, 8> buffer_copies;
    for (u32 mip = 0; mip < image.info.resources.levels; mip++) {
        const auto& mip_info = image.info.mips_layout[mip];
        const u32 width = std::max(image.info.size.width >> mip, 1u);
        const u32 height = std::max(image.info.size.height >> mip, 1u);
        const u32 depth = std::max(image.info.size.depth >> mip, 1u);
        if (arena_offset + mip_info.offset + mip_info.size > arena->size_bytes) {
            break;
        }
        buffer_copies.push_back(vk::BufferImageCopy{
            .bufferOffset = mip_info.offset,
            .bufferRowLength = mip_info.pitch,
            .bufferImageHeight = mip_info.height,
            .imageSubresource{
                .aspectMask = image.aspect_mask & ~vk::ImageAspectFlagBits::eStencil,
                .mipLevel = mip,
                .baseArrayLayer = 0,
                .layerCount = image.info.resources.layers,
            },
            .imageOffset = {0, 0, 0},
            .imageExtent = {width, height, depth},
        });
    }
    if (buffer_copies.empty()) {
        return false;
    }
    // bbport BB_TILE_BACK_LOG=1 (diagnostics): each image written back into the game's memory
    // because a texel buffer reads it, with the age of its last GPU write in submissions.
    static const bool tile_back_log = std::getenv("BB_TILE_BACK_LOG") != nullptr;
    if (tile_back_log) {
        static std::atomic<u32> printed{0};
        if (printed.fetch_add(1) < 400) {
            std::printf("Tile back: image %#llx %ux%u fmt %u tile %u size %llu, read %#llx+%u; last "
                        "GPU write %lld submissions ago, flags %#x\n",
                        (unsigned long long)image.info.guest_address, image.info.size.width,
                        image.info.size.height, u32(image.info.pixel_format),
                        u32(image.info.tile_mode), (unsigned long long)image.info.guest_size,
                        (unsigned long long)device_addr, size,
                        image.gpu_write_tick ? (long long)(scheduler.CurrentTick() -
                                                           image.gpu_write_tick)
                                             : -1ll,
                        u32(image.flags));
        }
    }
    auto& tile_manager = texture_cache.GetTileManager();
    note_uma_write();
    tile_manager.TileImage(image, buffer_copies, arena, arena_offset);
    DropShadows(device_addr, size);
    // A GPU write like any other: what the GPU copies there each frame (a render target read as a
    // texel buffer) goes to VRAM instead of crossing PCIe twice (written there, read back).
    if (GuestInPlace() && !WriteTracking()) {
        NoteGpuWrite(device_addr, size);
    }
    return true;
}


void BufferCache::NotePreuploadMapping(VAddr addr, u64 size, bool mapped) {
    if (!PreuploadEnabled() || size == 0) {
        return;
    }
    if (mapped) {
        // Only the game's GPU memory: direct memory of type 3 (write-combined "garlic") that the
        // GPU may access. Other memory is the CPU's; pre-uploading it would only cost VRAM.
        int prot = 0, type = -1;
        uintptr_t end = 0;
        if (!runtime_memory_vma_info(addr, &prot, &type, &end) || type != 3 || !(prot & 0x30)) {
            return;
        }
    }
    std::scoped_lock lk{preupload_mutex};
    const VAddr end = addr + size;
    // Remove what overlaps [addr, end), keeping the parts outside it.
    for (auto it = preupload_ranges.lower_bound(addr) == preupload_ranges.begin()
                       ? preupload_ranges.begin()
                       : std::prev(preupload_ranges.lower_bound(addr));
         it != preupload_ranges.end() && it->first < end;) {
        const VAddr start = it->first, stop = it->second;
        if (stop <= addr) {
            ++it;
            continue;
        }
        it = preupload_ranges.erase(it);
        if (start < addr) {
            preupload_ranges[start] = addr;
        }
        if (stop > end) {
            preupload_ranges[end] = stop;
        }
    }
    if (mapped) {
        preupload_ranges[addr] = end;
    }
}

void BufferCache::DropTwins(VAddr addr, u64 size) {
    if (TwinsEnabled()) {
        std::scoped_lock lk{twins_mutex};
        EraseTwins(addr, addr + size);
    }
}

void BufferCache::Preupload(u64 budget) {
    if (!PreuploadEnabled()) {
        return;
    }
    const bool full = PreuploadMode() == 2;
    // BB_FRAME_STATS: what the pre-upload put into the arena: regions for the first time, or again
    // (rewritten by the game since).
    static u32 report_frame = 0;
    if (BbStats::enabled && BbStats::frame_number.load(std::memory_order_relaxed) - report_frame >= 600) {
        report_frame = BbStats::frame_number.load(std::memory_order_relaxed);
        std::printf("Pre-upload: %.1f MB first, %.1f MB again in 600 frames; GPU write twins: %llu "
                    "writes without waiting, %.1f KB kept for the GPU, %.1f KB written by the game\n",
                    preupload_first_bytes / 1e6, preupload_again_bytes / 1e6,
                    (unsigned long long)twin_faults.exchange(0), twin_kept_bytes.exchange(0) / 1e3,
                    twin_guest_bytes.exchange(0) / 1e3);
        preupload_first_bytes = preupload_again_bytes = 0;
    }
    // Regions written within these frames are left alone: the game is still filling them.
    constexpr u32 QuietFrames = 10;
    // Regions looked at per call (CPU time bound): 256 x 4 MiB.
    constexpr u32 MaxRegions = 256;
    std::vector<std::pair<VAddr, VAddr>> ranges;
    {
        std::scoped_lock lk{preupload_mutex};
        ranges.assign(preupload_ranges.begin(), preupload_ranges.end());
    }
    if (ranges.empty()) {
        return;
    }
    const u32 frame = BbStats::frame_number.load(std::memory_order_relaxed);
    const u32 quiet_since = frame > QuietFrames ? frame - QuietFrames : 0;
    const u64 uploaded_before = BbStats::buffer_upload_bytes.load(std::memory_order_relaxed);
    // Start at the range holding the cursor (or the next one), wrap around once.
    std::size_t first = 0;
    while (first < ranges.size() && ranges[first].second <= preupload_cursor) {
        ++first;
    }
    if (first == ranges.size()) {
        first = 0;
    }
    u32 visited = 0;
    for (std::size_t n = 0; n < ranges.size() && visited < MaxRegions; ++n) {
        const auto [start, end] = ranges[(first + n) % ranges.size()];
        VAddr at = n == 0 ? std::max(start, preupload_cursor) : start;
        if (at >= end) {
            at = start;
        }
        while (at < end && visited < MaxRegions) {
            const VAddr region = at & ~(TRACKER_HIGHER_PAGE_SIZE - 1);
            const VAddr stop = std::min(end, region + TRACKER_HIGHER_PAGE_SIZE);
            ++visited;
            preupload_cursor = stop;
            if (memory_tracker->PreuploadCandidate(region, quiet_since, !full)) {
                const u64 first_block = at >> block_shift;
                const u64 last_block = (stop - 1) >> block_shift;
                const auto* arena = GetArena(first_block, last_block);
                const u64 region_before =
                    BbStats::buffer_upload_bytes.load(std::memory_order_relaxed);
                if (full) {
                    EnsureResident(arena, first_block, last_block);
                    SynchronizeMemory(arena, at, static_cast<u32>(stop - at), false, false);
                } else {
                    // Mode 1: only the parts already resident in the arena (no new VRAM).
                    const auto sync = [&](u64 block_begin, u64 block_end) {
                        const VAddr from = std::max<VAddr>(at, block_begin << block_shift);
                        const VAddr to = std::min<VAddr>(stop, block_end << block_shift);
                        if (from < to) {
                            SynchronizeMemory(arena, from, static_cast<u32>(to - from), false,
                                              false);
                        }
                    };
                    u64 cursor = first_block;
                    resident_ranges.ForEachGap(first_block, last_block + 1,
                                               [&](u64 gap_begin, u64 gap_end) {
                                                   sync(cursor, gap_begin);
                                                   cursor = gap_end;
                                               });
                    sync(cursor, last_block + 1);
                }
                const u64 region_bytes =
                    BbStats::buffer_upload_bytes.load(std::memory_order_relaxed) - region_before;
                if (memory_tracker->NotePreuploaded(region, frame) > 0) {
                    preupload_again_bytes += region_bytes;
                } else {
                    preupload_first_bytes += region_bytes;
                }
                const u64 uploaded =
                    BbStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before;
                if (uploaded >= budget) {
                    BbStats::preupload_bytes.fetch_add(uploaded, std::memory_order_relaxed);
                    return;
                }
            }
            at = stop;
        }
    }
    BbStats::preupload_bytes.fetch_add(
        BbStats::buffer_upload_bytes.load(std::memory_order_relaxed) - uploaded_before,
        std::memory_order_relaxed);
}

void BufferCache::SubmitPendingArenaBinds(Vulkan::SubmitInfo& info) {
    if (non_sparse_arenas) {
        // Nothing to bind: the arenas own their memory (vkQueueBindSparse is never called).
        ASSERT_MSG(pending_binds.empty(), "Pending sparse binds of arenas that own their memory");
        return;
    }
    // The submission going out has the tick before the current one.
    const u64 submitted = scheduler.CurrentTick() - 1;
    if (pending_binds.empty()) {
        QueueCopyBacks(submitted);
        QueuePromotions(submitted);
        return;
    }

    // bbport BB_GUEST_IN_PLACE: blocks moved in place wait for the submission that may still
    // upload into their VRAM copy (ProcessDemotions).
    const u64 wait_tick = bind_wait_tick;
    const auto wait_sema = scheduler.GetWorkSemaphore()->Handle();
    bind_wait_tick = 0;
    const u64 signal_tick = memory_semaphore.NextTick();
    const auto signal_sema = memory_semaphore.Handle();
    info.AddWait(signal_sema, signal_tick);

    // bbport arena repack: the copies of the blocks moved (RepackResidency) go first, after the
    // submissions before (their old slots hold the last bytes); the binds wait for them.
    u64 repack_wait = 0;
    if (!repack_moves.empty()) {
        auto moves = std::make_shared<std::vector<RepackMove>>(std::move(repack_moves));
        repack_moves.clear();
        repack_wait = ++repack_value;
        info.before_submit.push_back(
            [this, moves, value = repack_wait] { SubmitRepackCopies(*moves, value); });
    }
    const vk::Semaphore repack_sema = repack_semaphore;

    // The binds go into the queue right before the submission (BB_ASYNC_SUBMIT: later, from a
    // recording thread), after the submissions still on their way there.
    auto binds = std::make_shared<std::vector<ArenaBinds>>(std::move(pending_binds));
    pending_binds.clear();
    info.before_submit.push_back([this, binds, wait_tick, wait_sema, signal_tick, signal_sema,
                                  repack_wait, repack_sema] {
        std::vector<vk::SparseBufferMemoryBindInfo> buffer_binds;
        buffer_binds.reserve(binds->size());
        u64 ranges = 0;
        for (const auto& arena_binds : *binds) {
            ranges += arena_binds.binds.size();
            buffer_binds.emplace_back(vk::SparseBufferMemoryBindInfo{
                .buffer = arena_binds.arena->Handle(),
                .bindCount = static_cast<u32>(arena_binds.binds.size()),
                .pBinds = arena_binds.binds.data(),
            });
        }
        std::array<vk::Semaphore, 2> wait_semas{};
        std::array<u64, 2> wait_values{};
        u32 waits = 0;
        if (wait_tick) {
            wait_semas[waits] = wait_sema;
            wait_values[waits++] = wait_tick;
        }
        if (repack_wait) {
            wait_semas[waits] = repack_sema;
            wait_values[waits++] = repack_wait;
        }
        const vk::TimelineSemaphoreSubmitInfo timeline_si = {
            .waitSemaphoreValueCount = waits,
            .pWaitSemaphoreValues = waits ? wait_values.data() : nullptr,
            .signalSemaphoreValueCount = 1u,
            .pSignalSemaphoreValues = &signal_tick,
        };
        const vk::BindSparseInfo sparse_info = {
            .pNext = &timeline_si,
            .waitSemaphoreCount = waits,
            .pWaitSemaphores = waits ? wait_semas.data() : nullptr,
            .bufferBindCount = static_cast<u32>(buffer_binds.size()),
            .pBufferBinds = buffer_binds.data(),
            .signalSemaphoreCount = 1u,
            .pSignalSemaphores = &signal_sema,
        };
        const auto bind_start = std::chrono::steady_clock::now();
        auto submit_result = instance.GetGraphicsQueue().bindSparse(sparse_info);
        const double bind_ms = std::chrono::duration<double, std::milli>(
                                   std::chrono::steady_clock::now() - bind_start)
                                   .count();
        arena_bind_calls.fetch_add(1, std::memory_order_relaxed);
        arena_bind_ranges.fetch_add(ranges, std::memory_order_relaxed);
        arena_bind_signaled.store(signal_tick, std::memory_order_relaxed);
        if (bind_ms >= 50.0) {
            std::printf("Guest memory: vkQueueBindSparse of %llu ranges took %.0f ms in the driver\n",
                        (unsigned long long)ranges, bind_ms);
        }
        if (submit_result != vk::Result::eSuccess) {
            std::printf("Guest memory: vkQueueBindSparse of %llu ranges refused: %s\n",
                        (unsigned long long)ranges, vk::to_string(submit_result).c_str());
        }
        if (submit_result == vk::Result::eErrorDeviceLost) {
            Vulkan::Breadcrumbs::ReportDeviceLost("submit");
        }
        ASSERT_MSG(submit_result != vk::Result::eErrorDeviceLost, "Device lost during submit");
    });
    QueueCopyBacks(submitted); // bound with the next submission
    QueuePromotions(submitted);
}

void BufferCache::ReportArenaBinds() {
    const u64 signaled = arena_bind_signaled.load(std::memory_order_relaxed);
    const auto [result, done] =
        instance.GetDevice().getSemaphoreCounterValue(memory_semaphore.Handle());
    std::printf("Arena binds: %llu vkQueueBindSparse calls (%llu ranges); the last one signals %llu, "
                "the GPU is at %llu%s\n",
                (unsigned long long)arena_bind_calls.load(), (unsigned long long)arena_bind_ranges.load(),
                (unsigned long long)signaled,
                result == vk::Result::eSuccess ? (unsigned long long)done : 0ull,
                result == vk::Result::eSuccess && done < signaled
                    ? ": the submissions after it wait for a bind not done yet"
                    : "");
}

} // namespace VideoCore

namespace VideoCore {
void BufferCache::NoteWriteTick(VAddr address, u64 size) {
    WriteTicks().Note(address, size, scheduler.CurrentTick());
}
} // namespace VideoCore

namespace VideoCore {
bool BufferCache::GarlicInVramForLayer() {
    return GarlicInVram();
}
} // namespace VideoCore

namespace VideoCore {
u64 BufferCache::LayerMirrorFloor(u64 budget) {
    // BB_LAYER_MIRROR_FLOOR_PERCENT (25) of the driver's VRAM budget: the mirrors' share that the
    // texture collector's mark does not take from them (6 GB: ~1.4 GB, 4 GB: ~0.9 GB). Past it they
    // yield to images; under it images yield (the collector evicts more), up to the budget's
    // BB_VRAM_PROMOTE_PERCENT. Reading the game's memory over the bus costs far more on NVIDIA.
    static const u64 percent = [] {
        const char* v = std::getenv("BB_LAYER_MIRROR_FLOOR_PERCENT");
        return std::min<u64>(v && *v ? std::strtoull(v, nullptr, 10) : 25ull, 90ull);
    }();
    return budget / 100 * percent;
}

bool BufferCache::VramPromotionsPaused() {
    // VRAM nearly full (past BB_VRAM_PROMOTE_PERCENT of the driver's budget, default 90): no new
    // copies; the candidates wait, read in place meanwhile (#32: a card with 8 GB). Checked at
    // most once a second (the query goes to the driver).
    if (!instance.CanReportMemoryUsage()) {
        return false;
    }
    static const u64 percent = [] {
        const char* v = std::getenv("BB_VRAM_PROMOTE_PERCENT");
        return v && *v ? std::strtoull(v, nullptr, 10) : 90ull;
    }();
    static s64 checked_second = -1;
    static bool full = false;
    const s64 second = BbStats::coarse_second.load(std::memory_order_relaxed);
    if (second != checked_second) {
        checked_second = second;
        const u64 usage = instance.GetDeviceMemoryUsage();
        const u64 budget = instance.GetDeviceMemoryBudgetNow();
        // Also short of the texture collector's critical mark: the collector compares all of our
        // VRAM and can only free images, so copies past it had it evict textures in use (6 GB
        // GTX 1660 Ti: mark 3927 MiB, 1.8 GiB of copies, 200-1250 images evicted per 5 s).
        // Not below the mirrors' own share (LayerMirrorFloor), though: on a 4 GB card images and
        // the rest already held the usage past that point, no copy was made again once the old
        // ones went idle, and everything was read over the bus (5 FPS after 4 minutes).
        const u64 critical = BbStats::gc_critical_bytes.load(std::memory_order_relaxed);
        const bool under_floor = LayerMode() && BbLayer::GpuMemory::Get().ValidBytes() <
                                                    LayerMirrorFloor(budget);
        const bool near_critical =
            critical != 0 && usage + PromoteCriticalMargin >= critical && !under_floor;
        const bool now_full = (budget != 0 && usage * 100 > budget * percent) || near_critical;
        if (now_full != full) {
            std::printf("Guest memory: VRAM %llu of %llu MiB in use (texture collector critical at "
                        "%llu): copies of loaded blocks %s\n",
                        (unsigned long long)(usage >> 20), (unsigned long long)(budget >> 20),
                        (unsigned long long)(critical >> 20),
                        now_full ? "wait (read in place meanwhile)" : "resume");
        }
        full = now_full;
    }
    return full;
}
} // namespace VideoCore
