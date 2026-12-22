// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: an allocation refused for memory does not stop the game at once (upstream 0.8, adapted to
// unified memory, where "system memory" is the same RAM): the caches are told (the texture
// collector evicts sooner, at its next pass on the thread that records), what was already evicted
// is destroyed once the GPU is past it, and the allocation is tried again, then in other memory
// types (vram_retry.h). Only then does the game stop. BB_VRAM_FALLBACK=0: as before.
#pragma once

#include <cstdint>

#include "video_core/buffer_cache/vram_retry.h"
#include "video_core/renderer_vulkan/vk_common.h" // first: the Vulkan headers VMA is built with

#include <vk_mem_alloc.h>

namespace VideoCore::VramPressure {

/// BB_VRAM_FALLBACK (default 1).
bool FallbackEnabled();
/// An allocation was refused: the collector evicts sooner for 30 s. Any thread; frees nothing.
void NoteOutOfMemory();
/// Within the last 5 seconds: the collector treats memory as under pressure, and memory taken
/// ahead of need is not.
bool RecentlyExhausted();
/// Frees the memory of what was already evicted, where this thread may: set by the rasterizer
/// (`context` null: none). Returns false when it cannot here or nothing went.
using ReclaimFn = bool (*)(void* context);
void SetReclaim(ReclaimFn reclaim, void* context);
bool Reclaim();
/// BB_VRAM_ALLOC_LIMIT_MB (diagnostics): pretend that `bytes` more of device memory is refused.
bool TestFull(std::uint64_t bytes);

/// vmaCreateBuffer / vmaCreateImage with the steps of vram_retry.h; `info` is the request, and a
/// failure returns the driver's last refusal. `device_local`: subject to BB_VRAM_ALLOC_LIMIT_MB.
VkResult CreateBuffer(VmaAllocator allocator, const VkBufferCreateInfo& buffer_info,
                      const VmaAllocationCreateInfo& info, bool device_local, VkBuffer* buffer,
                      VmaAllocation* allocation, VmaAllocationInfo* out_info);
VkResult CreateImage(VmaAllocator allocator, const VkImageCreateInfo& image_info,
                     const VmaAllocationCreateInfo& info, VkImage* image,
                     VmaAllocation* allocation, VmaAllocationInfo* out_info);

} // namespace VideoCore::VramPressure
