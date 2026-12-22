// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: what is tried, in order, when the driver or VMA refuses an allocation for memory (upstream
// 0.8, "Out of VRAM does not stop the game", adapted to unified memory), and how long a refusal
// counts. No Vulkan here: tests/test_vram_retry.cpp.
#pragma once

#include <cstdint>

namespace VideoCore::VramRetry {

enum class Step {
    Budgeted,  ///< the request as made (VMA keeps it within the driver's budget)
    Driver,    ///< the same without VMA's budget check: the driver decides
    Reclaimed, ///< the same once the memory of what was already freed is back
    AnyMemory, ///< any other memory type the resource accepts
};

/// `attempt(step)` returns whether the allocation was made. `refused()` is told once, when the
/// request as made failed; `reclaim()` frees what the GPU has finished with and returns whether
/// anything went. `fallback` off (BB_VRAM_FALLBACK=0): nothing beyond the driver's own answer to
/// the request, as before the budget check knew the driver's budget.
/// Returns false when every step failed; `made` gets the step that succeeded.
template <typename Attempt, typename Refused, typename Reclaim>
bool Run(bool fallback, Attempt&& attempt, Refused&& refused, Reclaim&& reclaim,
         Step* made = nullptr) {
    const auto take = [&](Step step) {
        if (!attempt(step)) {
            return false;
        }
        if (made) {
            *made = step;
        }
        return true;
    };
    if (take(Step::Budgeted)) {
        return true;
    }
    if (fallback) {
        refused();
    }
    // A full budget alone never fails an allocation the driver can still make, and needs no
    // stall for the GPU.
    if (take(Step::Driver)) {
        return true;
    }
    if (!fallback) {
        return false;
    }
    if (reclaim() && take(Step::Reclaimed)) {
        return true;
    }
    return take(Step::AnyMemory);
}

/// The last refusal, in seconds of a steady clock: what stays careful for a while asks Recent().
struct Pressure {
    std::uint64_t refused_at = 0; ///< second + 1; 0: never

    void Note(std::uint64_t second) {
        refused_at = second + 1;
    }
    [[nodiscard]] bool Recent(std::uint64_t second, std::uint64_t seconds) const {
        return refused_at != 0 && second + 1 >= refused_at && second + 1 - refused_at < seconds;
    }
};

/// BB_VRAM_ALLOC_LIMIT_MB (tests): whether `bytes` more past `live` bytes of device memory is over
/// `limit`; 0: no limit.
inline bool OverTestLimit(std::uint64_t live, std::uint64_t bytes, std::uint64_t limit) {
    return limit != 0 && live + bytes > limit;
}

} // namespace VideoCore::VramRetry
