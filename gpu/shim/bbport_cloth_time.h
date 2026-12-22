// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the arithmetic of the steady cloth, plant and effect timing above 30 FPS (bbport_frame_rate.cpp; host test
// tests/test_cloth_time.cpp). From deadinside28/bloodborne_pc 2d754c6, based on ayozetr/bloodborne_linux@850c7869 and @a9f292a7
// (scripts/cloth.py, cloth_time.py, effect_time.py) by ayozetr, ethan, nick24051998 (GPL-2.0-or-later).
#pragma once

#include <algorithm>
#include <cmath>

namespace BbClothTime {

constexpr float Frame30 = 1.0f / 30.0f;

/// The cloth's and plants' steady step: it follows the frame's time at most 5 % a frame and never goes above 1/30 s, so a
/// stutter is no kick to capes and dresses.
struct Steady {
    float last = 0.0f;  ///< the previous step (0: none yet)
    float time = Frame30;
    float ratio = 1.0f; ///< the step's change from the previous one (time-corrected Verlet)

    void Next(float dt) {
        const float next = std::min(last > 0.0f ? std::clamp(dt, last * 0.95f, last * 1.05f) : dt, Frame30);
        ratio = last > 0.0f ? std::clamp(next / last, 0.5f, 2.0f) : 1.0f;
        time = last = next;
    }
};

/// The Verlet step's damping D (the share of the motion a step keeps): above 60 FPS as much is lost per second as at 60 FPS,
/// D^(60 x time). At 60 FPS and below it is the game's.
inline float Damping(float d, float time) {
    if (d > 0.0f && d < 1.0f) {
        const float k = std::clamp(time * 60.0f, 0.0f, 1.0f);
        if (k < 1.0f) {
            return std::pow(d, k);
        }
    }
    return d;
}

/// The effects' step in whole 1/60 s steps; the rest waits for the next frame. Below 1/60 s a step the effects' particles
/// stop expiring and pile up.
struct Accumulator {
    static constexpr float Step = 1.0f / 60.0f;
    float rest = 0.0f;

    float Next(float dt) {
        if (!std::isfinite(dt) || dt <= 0.0f) {
            return 0.0f;
        }
        rest += dt;
        const float whole = std::floor(rest / Step) * Step;
        rest -= whole;
        return whole;
    }
};

} // namespace BbClothTime
