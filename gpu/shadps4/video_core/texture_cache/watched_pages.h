// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: per guest page, how many tracked images protect it, readable without the texture
// cache's lock.
//
// Most write faults are on pages only the buffer cache protects. Each of them used to take the
// texture cache's lock (TextureCache::InvalidateMemory) only to find no image there, and waited
// whenever the draw recording thread held that lock to create or upload an image. With these
// counts the fault path (Rasterizer::OnWriteFault, OnCpuWritePrepare) skips the texture cache on a
// page no tracked image watches. BB_FAULT_SKIP_TEXTURES=0 turns the skip off.
//
// Counts change only under the texture cache's lock: up before the pages are protected
// (PageManager::UpdatePageWatchers<true>), down after they are unprotected. A page protected for an
// image therefore always counts it, and a fault that reads 0 had no image to invalidate (an image
// stops being tracked only when it is invalidated, so the images left on such a page are already
// dirty). Pages use the page manager's mapping: [addr >> 12, ceil((addr + size) / 4096)).

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <memory>

namespace VideoCore {

class WatchedPages {
public:
    static constexpr std::uint32_t PageBits = 12;      ///< the page manager's 4 KiB pages
    static constexpr std::uint32_t ChunkPageBits = 16; ///< 256 MiB of guest memory per chunk
    static constexpr std::uint64_t Limit = 1ull << 40; ///< above it a page always counts as watched

    WatchedPages() = default;
    WatchedPages(const WatchedPages&) = delete;
    WatchedPages& operator=(const WatchedPages&) = delete;
    ~WatchedPages() {
        for (auto& chunk : chunks) {
            delete[] chunk.load(std::memory_order_relaxed);
        }
    }

    static bool Enabled() {
        static const bool enabled = [] {
            const char* env = std::getenv("BB_FAULT_SKIP_TEXTURES");
            return !(env && env[0] == '0');
        }();
        return enabled;
    }

    /// Adds `delta` (+1 or -1) to the pages of [addr, addr + size). The texture cache's lock held.
    void Add(std::uint64_t addr, std::uint64_t size, int delta) {
        if (size == 0) {
            return;
        }
        std::uint64_t page = addr >> PageBits;
        const std::uint64_t end = std::min(PageEnd(addr, size), Limit >> PageBits);
        for (; page < end; ++page) {
            const std::uint64_t c = page >> ChunkPageBits;
            Counter* chunk = chunks[c].load(std::memory_order_acquire);
            if (!chunk) {
                if (delta < 0) {
                    continue; // never counted up: nothing to take back
                }
                chunk = new Counter[ChunkPages]();
                chunks[c].store(chunk, std::memory_order_release);
            }
            chunk[page & (ChunkPages - 1)].fetch_add(std::uint32_t(delta),
                                                     std::memory_order_acq_rel);
        }
    }

    /// Whether any page of [addr, addr + size) is watched by a tracked image. Any thread.
    bool AnyWatched(std::uint64_t addr, std::uint64_t size) const {
        if (size == 0) {
            return false;
        }
        const std::uint64_t end = PageEnd(addr, size);
        if (end > (Limit >> PageBits)) {
            return true;
        }
        for (std::uint64_t page = addr >> PageBits; page < end; ++page) {
            const Counter* chunk = chunks[page >> ChunkPageBits].load(std::memory_order_acquire);
            if (!chunk) {
                // The whole chunk is unwatched: jump to the next one.
                page |= ChunkPages - 1;
                continue;
            }
            if (chunk[page & (ChunkPages - 1)].load(std::memory_order_acquire) != 0) {
                return true;
            }
        }
        return false;
    }

private:
    using Counter = std::atomic<std::uint32_t>;
    static constexpr std::uint64_t ChunkPages = 1ull << ChunkPageBits;
    static constexpr std::uint64_t PageEnd(std::uint64_t addr, std::uint64_t size) {
        return (addr + size + (1ull << PageBits) - 1) >> PageBits;
    }

    std::array<std::atomic<Counter*>, (Limit >> (PageBits + ChunkPageBits))> chunks{};
};

} // namespace VideoCore
