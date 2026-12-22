// SPDX-License-Identifier: GPL-3.0-or-later
// A refused allocation (gpu/shadps4/video_core/buffer_cache/vram_retry.h): the order of the retries,
// BB_VRAM_FALLBACK=0, the pressure window and the simulated full card (no GPU, no game).
//   clang++ -std=c++20 -UNDEBUG -Igpu/shadps4 tests/test_vram_retry.cpp -o vram-retry-test &&
//     ./vram-retry-test
#include <cassert>
#include <cstdio>
#include <vector>

#include "video_core/buffer_cache/vram_retry.h"

using namespace VideoCore::VramRetry;

namespace {
struct Result {
    bool made = false;
    Step step = Step::Budgeted;
    std::vector<Step> tried;
    int refused = 0, reclaims = 0;
};

/// The allocation succeeds from `works` on (-1: never); reclaim finds `freed`.
Result Try(bool fallback, int works, bool freed) {
    Result r;
    r.made = Run(
        fallback,
        [&](Step step) {
            r.tried.push_back(step);
            return works >= 0 && static_cast<int>(step) >= works;
        },
        [&] { ++r.refused; },
        [&] {
            ++r.reclaims;
            return freed;
        },
        &r.step);
    return r;
}
} // namespace

int main() {
    using enum Step;
    { // room: one attempt, nothing else happens
        const auto r = Try(true, 0, true);
        assert(r.made && r.step == Budgeted && r.tried.size() == 1 && !r.refused && !r.reclaims);
    }
    { // only the budget refused: the driver makes it, without a stall
        const auto r = Try(true, 1, true);
        assert(r.made && r.step == Driver && r.refused == 1 && !r.reclaims);
    }
    { // freeing helps
        const auto r = Try(true, 2, true);
        assert(r.made && r.step == Reclaimed && r.reclaims == 1);
        assert((r.tried == std::vector{Budgeted, Driver, Reclaimed}));
    }
    { // nothing to free (or not safe here): no second identical attempt, other types at once
        const auto r = Try(true, 3, false);
        assert(r.made && r.step == AnyMemory);
        assert((r.tried == std::vector{Budgeted, Driver, AnyMemory}));
    }
    { // every step refused
        const auto r = Try(true, -1, true);
        assert(!r.made && r.tried.size() == 4 && r.refused == 1 && r.reclaims == 1);
    }
    { // BB_VRAM_FALLBACK=0: the request and the driver's own answer, no reclaim, no other type
        const auto r = Try(false, -1, true);
        assert(!r.made && (r.tried == std::vector{Budgeted, Driver}) && !r.refused && !r.reclaims);
        const auto budget = Try(false, 1, true);
        assert(budget.made && budget.step == Driver); // the budget alone never fails it
    }

    Pressure pressure;
    assert(!pressure.Recent(0, 5) && !pressure.Recent(100, 5));
    pressure.Note(0); // a clock at 0 counts too
    assert(pressure.Recent(0, 5) && pressure.Recent(4, 5) && !pressure.Recent(5, 5));
    pressure.Note(100);
    assert(pressure.Recent(104, 5) && !pressure.Recent(105, 5) && !pressure.Recent(99, 5));

    assert(!OverTestLimit(1000, 1000, 0));
    assert(!OverTestLimit(900, 100, 1000));
    assert(OverTestLimit(900, 101, 1000));

    std::puts("vram retry: ok");
}
