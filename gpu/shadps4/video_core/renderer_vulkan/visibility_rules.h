// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the rules of the game's visibility tests (vk_visibility.h), apart from Vulkan and the
// game's memory so that tests/test_visibility.cpp can check them.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace Visibility {

/// A test's counters: for each depth block the count when it began, then the count when it ended.
/// The game adds up end minus begin once bit 63 of every one is set.
inline constexpr std::uint64_t Ready = 1ull << 63;
inline constexpr std::uint32_t MaxBlocks = 16;
inline constexpr std::uint32_t MaxWords = MaxBlocks * 2;
/// Counted by each block for a visible box: far over the 10 samples the game asks for.
inline constexpr std::uint64_t SeenPerBlock = 0x2FFFFFF;

using Words = std::array<std::uint64_t, MaxWords>;

inline void Answer(Words& words, std::uint32_t blocks, bool seen) {
    for (std::uint32_t i = 0; i < blocks; ++i) {
        words[i * 2] = Ready;
        words[i * 2 + 1] = Ready | (seen ? SeenPerBlock : 0);
    }
}

/// What an unanswered test holds: not ready for the game, and ours to recognise. An answer is only
/// written over these very words: memory the game freed or used for another test is left alone.
inline void Mark(Words& words, std::uint32_t blocks, std::uint64_t serial) {
    for (std::uint32_t i = 0; i < blocks * 2; ++i) {
        words[i] = 0x2BB0'0000'0000'0000ull | (serial & 0xFF'FFFF'FFFFull) << 8 | i;
    }
}

enum class Box {
    Measure, ///< its samples tell whether it is hidden
    Near,    ///< cut by the near (or far) plane or behind the camera: what is cut away is not hidden
    Small,   ///< may cover no pixel at all, in this frame's jitter or in any
    Edge,    ///< at the border of the picture or outside: about to come in
};

struct Point {
    float x, y;
};
/// A convex outline; clipping the (at most eight-sided) one of a box adds four corners at most.
struct Outline {
    std::array<Point, 16> points;
    std::uint32_t size = 0;
    void Add(Point p) {
        if (size < points.size()) {
            points[size++] = p;
        }
    }
};

inline float Turn(Point a, Point b, Point c) {
    return (b.x - a.x) * (c.y - a.y) - (b.y - a.y) * (c.x - a.x);
}

/// The convex hull (monotone chain).
inline Outline Hull(std::array<Point, 8> points) {
    std::ranges::sort(points, [](Point a, Point b) { return a.x != b.x ? a.x < b.x : a.y < b.y; });
    Outline hull;
    const auto chain = [&](auto first, auto last) {
        const std::uint32_t base = hull.size;
        for (; first != last; ++first) {
            while (hull.size >= base + 2 &&
                   Turn(hull.points[hull.size - 2], hull.points[hull.size - 1], *first) <= 0) {
                --hull.size;
            }
            hull.Add(*first);
        }
        --hull.size; // the next chain begins with it
    };
    chain(points.begin(), points.end());
    chain(points.rbegin(), points.rend());
    return hull;
}

/// The part of the outline with sign * (x or y) <= limit.
inline Outline Cut(const Outline& in, bool vertical, float sign, float limit) {
    Outline out;
    const auto over = [&](Point p) { return sign * (vertical ? p.y : p.x) - limit; };
    for (std::uint32_t i = 0; i < in.size; ++i) {
        const Point a = in.points[i], b = in.points[(i + 1) % in.size];
        const float da = over(a), db = over(b);
        if (da <= 0) {
            out.Add(a);
        }
        if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
            const float t = da / (da - db);
            out.Add({a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t});
        }
    }
    return out;
}

/// The width of a convex outline where it is narrowest.
inline float Narrowest(const Outline& o) {
    if (o.size < 3) {
        return 0;
    }
    float narrowest = 1e30f;
    for (std::uint32_t i = 0; i < o.size; ++i) {
        const Point a = o.points[i], b = o.points[(i + 1) % o.size];
        const float length = std::hypot(b.x - a.x, b.y - a.y);
        if (length < 1e-3f) {
            continue;
        }
        float width = 0;
        for (std::uint32_t k = 0; k < o.size; ++k) {
            width = std::max(width, std::abs(Turn(a, b, o.points[k])) / length);
        }
        narrowest = std::min(narrowest, width);
    }
    return narrowest == 1e30f ? 0 : narrowest;
}

/// `box`: three half axes and the centre in clip space (what the game gives its box shader).
/// `min_pixels`: a box whose outline is narrower than that within the picture is not measured.
inline Box Judge(std::span<const float, 16> box, float width, float height, float min_pixels) {
    std::array<Point, 8> corners;
    for (std::uint32_t corner = 0; corner < 8; ++corner) {
        float p[4];
        for (std::uint32_t c = 0; c < 4; ++c) {
            p[c] = box[12 + c];
            for (std::uint32_t axis = 0; axis < 3; ++axis) {
                p[c] += corner >> axis & 1 ? box[axis * 4 + c] : -box[axis * 4 + c];
            }
        }
        // Inside both depth planes, whichever way depth runs. Written so that NaN fails.
        if (!(p[3] > 0.01f && p[2] > 0.0f && p[2] < p[3])) {
            return Box::Near;
        }
        corners[corner] = {(p[0] / p[3] * 0.5f + 0.5f) * width,
                           (p[1] / p[3] * 0.5f + 0.5f) * height};
        if (!(std::abs(corners[corner].x) < 1e7f && std::abs(corners[corner].y) < 1e7f)) {
            return Box::Near;
        }
    }
    const Outline whole = Hull(corners);
    Outline shown = Cut(whole, false, 1, width);
    shown = Cut(shown, false, -1, 0);
    shown = Cut(shown, true, 1, height);
    shown = Cut(shown, true, -1, 0);
    if (Narrowest(shown) >= min_pixels) {
        return Box::Measure;
    }
    return Narrowest(whole) < min_pixels ? Box::Small : Box::Edge;
}

} // namespace Visibility
