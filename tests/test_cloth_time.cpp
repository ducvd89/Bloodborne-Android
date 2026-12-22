// SPDX-License-Identifier: GPL-2.0-or-later
// The arithmetic of the steady cloth, plant and effect timing (gpu/shim/bbport_cloth_time.h).
//   c++ -std=c++20 -O1 -Wall -Wextra -Werror -Igpu/shim tests/test_cloth_time.cpp -o out/cloth-time-test && out/cloth-time-test
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>

#include "bbport_cloth_time.h"

static bool Near(float a, float b) { return std::fabs(a - b) <= 1e-6f; }

int main() {
    using namespace BbClothTime;
    // The first frame as it is; a stutter moves the step by 5 % a frame; never above 1/30 s.
    Steady s;
    s.Next(1.0f / 120.0f);
    assert(Near(s.time, 1.0f / 120.0f) && s.ratio == 1.0f);
    s.Next(1.0f / 30.0f);
    assert(Near(s.time, 1.05f / 120.0f) && Near(s.ratio, 1.05f));
    s.Next(1.0f / 480.0f);
    assert(Near(s.time, 1.05f * 0.95f / 120.0f) && Near(s.ratio, 0.95f));
    Steady slow;
    slow.Next(1.0f / 20.0f);
    assert(slow.time == Frame30 && slow.ratio == 1.0f);
    slow.Next(1.0f / 20.0f); // held at the cap: no change, so no ratio either
    assert(slow.time == Frame30 && slow.ratio == 1.0f);

    // Damping: the game's up to 60 FPS, the same per second above it.
    assert(Damping(0.98f, 1.0f / 30.0f) == 0.98f && Damping(0.98f, 1.0f / 60.0f) == 0.98f);
    assert(Near(Damping(0.98f, 1.0f / 120.0f), std::sqrt(0.98f)));
    assert(Damping(0.0f, 1.0f / 120.0f) == 0.0f && Damping(1.0f, 1.0f / 120.0f) == 1.0f);

    // The effects' accumulator: 1/30 a frame at 30 FPS; at 120 FPS every other frame one 1/60 s step.
    Accumulator a;
    assert(a.Next(Frame30) == Frame30 && a.rest == 0.0f);
    int steps = 0;
    float total = 0.0f;
    for (int i = 0; i < 120; ++i) {
        const float step = a.Next(1.0f / 120.0f);
        steps += step > 0.0f;
        total += step;
    }
    assert(steps == 60 && std::fabs(total - 1.0f) <= 1.0f / 60.0f);
    // At 144 FPS the steps are whole and the total follows real time.
    Accumulator b;
    total = 0.0f;
    for (int i = 0; i < 1440; ++i) {
        const float step = b.Next(1.0f / 144.0f);
        assert(step == 0.0f || step == Accumulator::Step);
        total += step;
    }
    assert(std::fabs(total - 10.0f) <= 2.0f / 60.0f);
    assert(b.Next(0.0f) == 0.0f && b.Next(-1.0f) == 0.0f && b.Next(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    std::puts("cloth time test: ok");
    return 0;
}
