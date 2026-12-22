// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: see vram_pressure.h.
#include "video_core/buffer_cache/vram_pressure.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "bbport_toggles.h"
#include "video_core/renderer_vulkan/vk_scheduler.h" // texture_cache.h needs it
#include "video_core/texture_cache/texture_cache.h"

namespace VideoCore::VramPressure {

namespace {
std::mutex state_mutex;
VramRetry::Pressure pressure;
std::atomic<std::uint64_t> pressure_until_second{0}; ///< RecentlyExhausted without the mutex
std::atomic<ReclaimFn> reclaim_fn{nullptr};
std::atomic<void*> reclaim_context{nullptr};
constexpr std::uint64_t PressureSeconds = 5;

std::uint64_t Second() {
    return std::uint64_t(std::chrono::duration_cast<std::chrono::seconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count());
}

/// The request of a later step: without VMA's budget check, then in any memory type.
VmaAllocationCreateInfo Request(const VmaAllocationCreateInfo& info, VramRetry::Step step) {
    VmaAllocationCreateInfo request = info;
    if (step != VramRetry::Step::Budgeted) {
        request.flags &= ~VMA_ALLOCATION_CREATE_WITHIN_BUDGET_BIT;
    }
    if (step == VramRetry::Step::AnyMemory) {
        // Host-first is the other preference VMA knows; where every heap is device local it is
        // the same memory, and VMA goes through all types the resource accepts.
        request.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
        request.preferredFlags = 0;
    }
    return request;
}

bool OutOfMemory(VkResult result) {
    return result == VK_ERROR_OUT_OF_DEVICE_MEMORY || result == VK_ERROR_OUT_OF_HOST_MEMORY;
}

/// One line at most a second.
void Report(const char* what, VramRetry::Step step, std::uint64_t bytes) {
    static std::atomic<std::uint64_t> printed{0};
    const std::uint64_t now = Second();
    if (printed.exchange(now, std::memory_order_relaxed) == now) {
        return;
    }
    const char* how = step == VramRetry::Step::Driver      ? "over the driver's budget"
                      : step == VramRetry::Step::Reclaimed ? "after freeing evicted textures"
                                                           : "in another memory type";
    std::printf("GPU memory was short: %s of %llu KiB made %s; textures go sooner\n", what,
                (unsigned long long)(bytes >> 10), how);
}

template <typename Create>
VkResult Retry(const char* what, std::uint64_t bytes, bool device_local,
               const VmaAllocationCreateInfo& info, Create&& create) {
    VkResult result = VK_SUCCESS;
    VramRetry::Step made = VramRetry::Step::Budgeted;
    const bool done = VramRetry::Run(
        FallbackEnabled(),
        [&](VramRetry::Step step) {
            // The simulated full card refuses the preferred memory; another type stays.
            if (device_local && step != VramRetry::Step::AnyMemory && TestFull(bytes)) {
                result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
                return false;
            }
            const VmaAllocationCreateInfo request = Request(info, step);
            result = create(request);
            return result == VK_SUCCESS;
        },
        [&] {
            if (OutOfMemory(result)) {
                NoteOutOfMemory();
            }
        },
        [] { return Reclaim(); }, &made);
    if (done && made != VramRetry::Step::Budgeted && FallbackEnabled()) {
        Report(what, made, bytes);
    } else if (!done) {
        std::printf("GPU memory is exhausted: %s of %llu KiB refused (%d) after %s. Close other "
                    "apps, or lower the render resolution or BB_GC_BUDGET_MB\n",
                    what, (unsigned long long)(bytes >> 10), int(result),
                    FallbackEnabled() ? "freeing evicted textures and trying every memory type"
                                      : "one attempt (BB_VRAM_FALLBACK=0)");
        std::fflush(stdout);
    }
    return result;
}
} // namespace

bool FallbackEnabled() {
    static const bool on = [] {
        const char* env = std::getenv("BB_VRAM_FALLBACK");
        return !env || env[0] != '0';
    }();
    return on;
}

void NoteOutOfMemory() {
    {
        std::scoped_lock lk{state_mutex};
        const std::uint64_t now = Second();
        pressure.Note(now);
        pressure_until_second.store(now + PressureSeconds, std::memory_order_release);
    }
    TextureCache::NoteVramShort();
}

bool RecentlyExhausted() {
    if (pressure_until_second.load(std::memory_order_acquire) == 0) {
        return false; // never refused: no clock read
    }
    std::scoped_lock lk{state_mutex};
    return pressure.Recent(Second(), PressureSeconds);
}

void SetReclaim(ReclaimFn reclaim, void* context) {
    reclaim_context.store(context, std::memory_order_release);
    reclaim_fn.store(context ? reclaim : nullptr, std::memory_order_release);
}

bool Reclaim() {
    const ReclaimFn reclaim = reclaim_fn.load(std::memory_order_acquire);
    return reclaim && reclaim(reclaim_context.load(std::memory_order_acquire));
}

bool TestFull(std::uint64_t bytes) {
    static const std::uint64_t limit = [] {
        const char* env = std::getenv("BB_VRAM_ALLOC_LIMIT_MB");
        return env ? std::uint64_t(std::strtoull(env, nullptr, 10)) << 20 : 0;
    }();
    if (limit == 0) {
        return false;
    }
    const std::uint64_t live = BbStats::device_alloc_bytes.load(std::memory_order_relaxed) -
                               BbStats::device_free_bytes.load(std::memory_order_relaxed);
    return VramRetry::OverTestLimit(live, bytes, limit);
}

VkResult CreateBuffer(VmaAllocator allocator, const VkBufferCreateInfo& buffer_info,
                      const VmaAllocationCreateInfo& info, bool device_local, VkBuffer* buffer,
                      VmaAllocation* allocation, VmaAllocationInfo* out_info) {
    return Retry("a buffer", buffer_info.size, device_local, info,
                 [&](const VmaAllocationCreateInfo& request) {
                     return vmaCreateBuffer(allocator, &buffer_info, &request, buffer, allocation,
                                            out_info);
                 });
}

VkResult CreateImage(VmaAllocator allocator, const VkImageCreateInfo& image_info,
                     const VmaAllocationCreateInfo& info, VkImage* image,
                     VmaAllocation* allocation, VmaAllocationInfo* out_info) {
    // The size is only known to the driver: 4 bytes a texel of level 0 does for the log and the
    // simulated limit.
    const std::uint64_t bytes = std::uint64_t{image_info.extent.width} * image_info.extent.height *
                                image_info.extent.depth * image_info.arrayLayers * 4;
    return Retry("an image", bytes, true, info, [&](const VmaAllocationCreateInfo& request) {
        return vmaCreateImage(allocator, &image_info, &request, image, allocation, out_info);
    });
}

} // namespace VideoCore::VramPressure
