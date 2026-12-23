// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: a compute queue's counter that went back. The game counts its compute submissions in a
// 32-bit label (RELEASE_MEM: 0x32, 0x33, 0x34, ...) and the graphics queue waits for a count
// (WAIT_REG_MEM). Seen once on Android while loading: the queue had finished 0x34, the memory held
// 0x33 again, the graphics queue waited for 0x34 forever and the game for the GPU. What wrote the
// old value is not known. This keeps the last counts the command thread wrote; a wait unmet for a
// second whose label holds exactly the count before the last one gets the last one back, and the
// log says what is known. Any other value is only reported.
// BB_LABEL_REPAIR=0: report only. BB_LABEL_LOSS_TEST=N (tests): causes it once, at a wait for the
// last count of a label that has counted N times.
// No Vulkan and no game here: tests/test_label_guard.cpp.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>

namespace BbLabelGuard {

struct Entry {
    std::atomic<std::uint64_t> address{0};
    std::uint32_t last = 0;     ///< the last value the command thread wrote
    std::uint32_t previous = 0; ///< the one before it
    std::uint32_t run = 0;      ///< writes in a row that each added 1
    std::uint32_t read_back = 0; ///< the label right after the last write
    std::uint64_t written_us = 0;
    // Writes of GPU results over the label (any thread).
    std::atomic<std::uint32_t> overlaps{0};
    std::atomic<std::uint32_t> overlap_value{0};
    std::atomic<std::uint64_t> overlap_us{0};
};

enum class Verdict {
    Unknown, ///< not a label written here
    Pending, ///< the label holds the last value written, or the last one does not meet the wait
    Lost,    ///< a counter that holds the count before the last one
    Changed, ///< another value than the last one written
};

class Table {
public:
    /// The command thread wrote `value` to the label at `address`, which then read `read_back`.
    Entry& Note(std::uint64_t address, std::uint32_t value, std::uint32_t read_back,
                std::uint64_t now_us) {
        Entry* entry = Find(address);
        if (!entry) {
            entry = &entries[next];
            next = (next + 1) % entries.size();
            entry->address.store(0, std::memory_order_release);
            entry->run = 0;
            entry->last = value;
            entry->overlaps.store(0, std::memory_order_relaxed);
            entry->address.store(address, std::memory_order_release);
        } else {
            entry->run = value == entry->last + 1 ? entry->run + 1 : 0;
        }
        entry->previous = entry->last;
        entry->last = value;
        entry->read_back = read_back;
        entry->written_us = now_us;
        return *entry;
    }

    /// GPU results of `size` bytes were written to `address` (any thread).
    void NoteOverlap(std::uint64_t address, const void* data, std::uint64_t size,
                     std::uint64_t (*now_us)()) {
        for (Entry& entry : entries) {
            const std::uint64_t label = entry.address.load(std::memory_order_acquire);
            if (label == 0 || label < address || label + 4 > address + size) {
                continue;
            }
            std::uint32_t value;
            __builtin_memcpy(&value, static_cast<const std::uint8_t*>(data) + (label - address), 4);
            entry.overlap_value.store(value, std::memory_order_relaxed);
            entry.overlap_us.store(now_us(), std::memory_order_relaxed);
            entry.overlaps.fetch_add(1, std::memory_order_relaxed);
        }
    }

    [[nodiscard]] Entry* Find(std::uint64_t address) {
        for (Entry& entry : entries) {
            if (address != 0 && entry.address.load(std::memory_order_relaxed) == address) {
                return &entry;
            }
        }
        return nullptr;
    }

    /// A wait on `address` is unmet with `current` in memory; `last_meets`: the last value written
    /// would meet it. Lost needs a counter (three counts in a row), so a flag the game resets
    /// itself is never written again.
    [[nodiscard]] static Verdict Judge(const Entry* entry, std::uint32_t current, bool last_meets) {
        if (!entry) {
            return Verdict::Unknown;
        }
        if (current == entry->last || !last_meets) {
            return Verdict::Pending;
        }
        return entry->run >= 2 && current == entry->previous ? Verdict::Lost : Verdict::Changed;
    }

private:
    std::array<Entry, 16> entries{};
    std::uint32_t next = 0; ///< the command thread only
};

inline Table labels;

} // namespace BbLabelGuard
