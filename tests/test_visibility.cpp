// SPDX-License-Identifier: GPL-2.0-or-later
// gpu/shadps4/video_core/renderer_vulkan/visibility_rules.h: the words the game reads, and which boxes may be measured at all.
// c++ -std=c++20 -O2 -Wall -Wextra -Igpu/shadps4 tests/test_visibility.cpp -o out/visibility-test && out/visibility-test
#undef NDEBUG
#include <cassert>
#include <cstdio>
#include <limits>
#include <random>
#include <set>
#include <vector>

#include "video_core/renderer_vulkan/visibility_rules.h"

namespace {
using namespace Visibility;

constexpr double Width = 960, Height = 540, MinPixels = 4, NearZ = 0.1, FarZ = 1000;
using Clip = std::array<float, 16>;
struct Vec {
    double x, y, z;
};
struct Point {
    double x, y;
};

const char* NameOf(Box b) {
    constexpr const char* names[]{"Measure", "Near", "Small", "Edge"};
    return names[static_cast<int>(b)];
}

Box Of(const Clip& box, double min_pixels = MinPixels) {
    return Judge(box, float(Width), float(Height), float(min_pixels));
}

/// Judge's mistakes are counted, not asserted: one run shows them all.
int failures = 0;
void Fail(const char* what, const Clip& box, const char* wanted) {
    ++failures;
    std::printf("FAIL %s: %s, wanted %s\n    box", what, NameOf(Of(box)), wanted);
    for (int i = 0; i < 16; ++i) std::printf("%s%.9g", i % 4 ? " " : i ? " | " : " ", box[i]);
    std::printf("\n");
}
void Expect(const char* what, const Clip& box, Box wanted) {
    if (Of(box) != wanted) Fail(what, box, NameOf(wanted));
}

// ---- The counters ----

enum class Seen { Polls, Hidden, Visible };
/// What the game does with them.
Seen Game(const Words& w, std::uint32_t blocks) {
    std::uint64_t sum = 0;
    for (std::uint32_t i = 0; i < blocks * 2; ++i) {
        if (!(w[i] >> 63)) return Seen::Polls;
    }
    for (std::uint32_t i = 0; i < blocks; ++i) sum += w[2 * i + 1] - w[2 * i];
    return sum <= 10 ? Seen::Hidden : Seen::Visible;
}

void Counters() {
    constexpr std::uint64_t untouched = 0xDEAD'BEEF'0BAD'F00Dull;
    for (const std::uint32_t blocks : {8u, 16u}) {
        std::set<std::uint64_t> answers{0}; // and a zeroed block
        for (const bool seen : {false, true}) {
            Words w;
            w.fill(untouched);
            Answer(w, blocks, seen);
            assert(Game(w, blocks) == (seen ? Seen::Visible : Seen::Hidden));
            for (std::uint32_t i = blocks * 2; i < MaxWords; ++i) assert(w[i] == untouched);
            answers.insert(w.begin(), w.begin() + blocks * 2);
        }
        std::set<std::uint64_t> marks;
        std::size_t written = 0;
        for (const std::uint64_t serial : {0ull, 1ull, 2ull, 255ull, 256ull, 1ull << 31, 1ull << 32, (1ull << 40) - 1}) {
            Words w;
            w.fill(untouched);
            Mark(w, blocks, serial);
            assert(Game(w, blocks) == Seen::Polls);
            for (std::uint32_t i = 0; i < blocks * 2; ++i) {
                assert(!(w[i] >> 63) && !answers.contains(w[i]));
                marks.insert(w[i]);
            }
            written += blocks * 2;
            assert(marks.size() == written); // all differ: by position and by serial
            for (std::uint32_t i = blocks * 2; i < MaxWords; ++i) assert(w[i] == untouched);
            // The game may look while the answer is being written: not ready before the last word.
            Words answer{};
            Answer(answer, blocks, false);
            for (std::uint32_t i = 0; i < blocks * 2; ++i) {
                assert(Game(w, blocks) == Seen::Polls);
                w[i] = answer[i];
            }
            assert(Game(w, blocks) == Seen::Hidden);
        }
    }
}

// ---- The boxes ----

struct Camera {
    double fov; ///< vertical, degrees
    double yaw = 0, pitch = 0;
    Vec eye{0, 0, 0};
    double ScaleY() const {
        return 1 / std::tan(fov * M_PI / 360);
    }
    double ScaleX() const {
        return ScaleY() * Height / Width;
    }
    /// Projection times view, rows; the camera looks along +z, depth 0 (near) to w (far).
    std::array<std::array<double, 4>, 4> Matrix() const {
        const double cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const double view[3][3]{{cy, 0, -sy}, {-sp * sy, cp, -sp * cy}, {cp * sy, sp, cp * cy}};
        double v[3][4];
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) v[r][c] = view[r][c];
            v[r][3] = -(view[r][0] * eye.x + view[r][1] * eye.y + view[r][2] * eye.z);
        }
        const double a = FarZ / (FarZ - NearZ);
        std::array<std::array<double, 4>, 4> m;
        for (int c = 0; c < 4; ++c) {
            m[0][c] = ScaleX() * v[0][c];
            m[1][c] = ScaleY() * v[1][c];
            m[2][c] = a * v[2][c] - (c == 3 ? a * NearZ : 0);
            m[3][c] = v[2][c];
        }
        return m;
    }
};

Clip Project(const Camera& camera, const std::array<Vec, 3>& axes, Vec centre) {
    const auto m = camera.Matrix();
    Clip out;
    for (int i = 0; i < 4; ++i) {
        const Vec v = i < 3 ? axes[i] : centre;
        for (int r = 0; r < 4; ++r) {
            out[i * 4 + r] = float(m[r][0] * v.x + m[r][1] * v.y + m[r][2] * v.z + (i == 3 ? m[r][3] : 0));
        }
    }
    return out;
}
Clip Upright(const Camera& camera, Vec half, Vec centre) {
    return Project(camera, {{{half.x, 0, 0}, {0, half.y, 0}, {0, 0, half.z}}}, centre);
}

/// The box as the GPU sees it, by another way than the header's: all corners, then a polygon.
struct Shape {
    double near_w = 1e300;        ///< the smallest w of a corner
    bool near_clipped = false;    ///< a corner lies before the near plane
    double width = 0, height = 0; ///< of the rectangle shown, in pixels
    double area = 0;              ///< of the outline shown, in pixels
};
Shape Look(const Clip& b) {
    Shape s;
    std::vector<Point> p;
    double x0 = 1e300, x1 = -1e300, y0 = 1e300, y1 = -1e300;
    for (const int i : {-1, 1}) for (const int j : {-1, 1}) for (const int k : {-1, 1}) {
        const auto at = [&](int c) { return double(b[12 + c]) + i * double(b[c]) + j * double(b[4 + c]) + k * double(b[8 + c]); };
        const double w = at(3), x = (at(0) / w + 1) / 2 * Width, y = (at(1) / w + 1) / 2 * Height;
        s.near_w = std::min(s.near_w, w);
        s.near_clipped |= at(2) < 0;
        p.push_back({x, y});
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    if (!(s.near_w > 0)) return s;
    s.width = std::clamp(x1, 0., Width) - std::clamp(x0, 0., Width);
    s.height = std::clamp(y1, 0., Height) - std::clamp(y0, 0., Height);
    // Convex hull, cut by the four sides of the picture.
    std::sort(p.begin(), p.end(), [](Point a, Point c) { return a.x != c.x ? a.x < c.x : a.y < c.y; });
    const auto half = [](const std::vector<Point>& in) {
        std::vector<Point> h;
        for (const Point q : in) {
            while (h.size() > 1) {
                const Point a = h[h.size() - 2], c = h.back();
                if ((c.x - a.x) * (q.y - a.y) - (c.y - a.y) * (q.x - a.x) > 0) break;
                h.pop_back();
            }
            h.push_back(q);
        }
        h.pop_back();
        return h;
    };
    std::vector<Point> hull = half(p);
    std::reverse(p.begin(), p.end());
    for (const Point q : half(p)) hull.push_back(q);
    for (int side = 0; side < 4; ++side) {
        const auto inside = [&](Point q) { return side == 0 ? q.x : side == 1 ? Width - q.x : side == 2 ? q.y : Height - q.y; };
        std::vector<Point> cut;
        for (std::size_t i = 0; i < hull.size(); ++i) {
            const Point a = hull[i], c = hull[(i + 1) % hull.size()];
            const double da = inside(a), dc = inside(c);
            if (da >= 0) cut.push_back(a);
            if ((da >= 0) != (dc >= 0)) cut.push_back({a.x + (c.x - a.x) * da / (da - dc), a.y + (c.y - a.y) * da / (da - dc)});
        }
        hull = cut;
    }
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const Point a = hull[i], c = hull[(i + 1) % hull.size()];
        s.area += (a.x * c.y - a.y * c.x) / 2;
    }
    s.area = std::abs(s.area);
    return s;
}

/// The half axes in any order and direction are the same box.
bool SameTurned(const Clip& box) {
    constexpr int orders[6][3]{{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}};
    for (const auto& order : orders) {
        for (int signs = 0; signs < 8; ++signs) {
            Clip turned = box;
            for (int i = 0; i < 12; ++i) turned[i] = (signs >> i / 4 & 1 ? -1 : 1) * box[order[i / 4] * 4 + i % 4];
            if (Of(turned) != Of(box)) return false;
        }
    }
    return true;
}

void Boxes() {
    for (const double fov : {30., 43., 60., 90., 110.}) {
        const Camera cam{fov};
        std::vector<Clip> all;
        const auto expect = [&](const char* what, const Clip& box, Box wanted) {
            Expect(what, box, wanted);
            all.push_back(box);
        };
        expect("in front", Upright(cam, {1, 1, 1}, {0, 0, 10}), Box::Measure);
        expect("in front, off centre", Upright(cam, {.5, .7, .3}, {1, -.8, 8}), Box::Measure);
        expect("covers the picture", Upright(cam, {50, 50, 1}, {0, 0, 5}), Box::Measure);
        const Camera turned{fov, 2.1, -.4, {30, 5, -12}}; // looks along (cos p sin yaw, sin p, cos p cos yaw)
        const double d = 12, cp = std::cos(-.4);
        const Vec ahead{30 + d * cp * std::sin(2.1), 5 + d * std::sin(-.4), -12 + d * cp * std::cos(2.1)};
        const Vec behind{60 - ahead.x, 10 - ahead.y, -24 - ahead.z};
        expect("in front of a turned camera", Upright(turned, {1, 1, 1}, ahead), Box::Measure);
        expect("behind a turned camera", Upright(turned, {1, 1, 1}, behind), Box::Near);

        expect("around the camera", Upright(cam, {1, 1, 1}, {0, 0, 0}), Box::Near);
        expect("around a turned camera", Upright(turned, {3, 3, 3}, {31, 4, -11}), Box::Near);
        expect("reaches behind the camera", Upright(cam, {1, 1, 1}, {0, 0, .9}), Box::Near);
        expect("beside the camera, reaches behind", Upright(cam, {1, 1, 9}, {4, 0, 8}), Box::Near);
        expect("behind the camera", Upright(cam, {1, 1, 1}, {0, 0, -10}), Box::Near);
        // Before the near plane but not behind the camera: its front is clipped away, and a wall may hide the rest.
        expect("front cut by the near plane", Upright(cam, {1, 1, 1}, {0, 0, 1.05}), Box::Near);

        expect("far and tiny", Upright(cam, {.01, .01, .01}, {3, 2, 50}), Box::Small);
        expect("flat, edge on", Upright(cam, {2, .0005, .5}, {0, 0, 10}), Box::Small);
        expect("narrow", Upright(cam, {.0005, 2, .5}, {0, 0, 10}), Box::Small);
        // A rod a hundredth of a pixel thick covers no pixel centre, however long, in any direction.
        const double r = std::sqrt(.5), thin = .0001;
        expect("thin and slanting", Project(cam, {{{r, r, 0}, {-r * thin, r * thin, 0}, {0, 0, thin}}}, {0, 0, 10}), Box::Small);

        // Each side: what shows of it is `shown` pixels wide (its far face reaches furthest in).
        for (int side = 0; side < 4; ++side) {
            const bool across = side < 2;
            const double scale = across ? cam.ScaleX() : cam.ScaleY(), size = across ? Width : Height;
            const auto reaching = [&](double shown) {
                const double c = (side % 2 ? 1 : -1) * ((1 - 2 * shown / size) * 11 / scale + 1);
                return Upright(cam, {1, 1, 1}, across ? Vec{c, 0, 10} : Vec{0, c, 10});
            };
            expect("a sliver shows", reaching(2), Box::Edge);
            expect("just outside", reaching(-1), Box::Edge);
            expect("far outside", reaching(-size), Box::Edge);
            expect("partly off, much shows", reaching(8), Box::Measure);
        }
        for (const Clip& box : all) {
            if (!SameTurned(box)) Fail("half axes turned", box, "the same for every order and sign");
        }
    }
    // Its rectangle overlaps a corner of the picture, the box itself does not.
    const Camera cam{60};
    const double x = 10 / cam.ScaleX(), y = 10 / cam.ScaleY(), r = std::sqrt(.5);
    const Clip past = Project(cam, {{{2 * r, -2 * r, 0}, {.1 * r, .1 * r, 0}, {0, 0, .1}}}, {x + .5, y + .5, 10});
    assert(Look(past).area == 0 && Look(past).width > MinPixels && Look(past).height > MinPixels);
    Expect("outside, past a corner", past, Box::Edge);

    // Not a number, or endless, in any place.
    constexpr float inf = std::numeric_limits<float>::infinity(), nan = std::numeric_limits<float>::quiet_NaN();
    const Clip good = Upright(cam, {1, 1, 1}, {0, 0, 10});
    for (int i = 0; i < 16; ++i) {
        for (const float bad : {nan, inf, -inf}) {
            Clip box = good;
            box[i] = bad;
            if (Of(box) == Box::Measure) Fail("not finite", box, "anything else");
        }
    }
    for (const float bad : {nan, inf, -inf}) {
        Clip box;
        box.fill(bad);
        if (Of(box) == Box::Measure) Fail("nothing finite", box, "anything else");
    }
}

void Random() {
    std::mt19937_64 bits(20270101);
    const auto in = [&](double lo, double hi) { return lo + (hi - lo) * double(bits() >> 11) * 0x1p-53; };
    std::array<int, 4> verdicts{};
    int behind = 0, small = 0, outside = 0, clipped = 0, turned = 0;
    double least = 1e300;
    const auto first = [](int& count, const char* what, const Clip& box, const char* wanted) {
        if (!count++) Fail(what, box, wanted);
    };
    constexpr int boxes = 300'000;
    for (int n = 0; n < boxes; ++n) {
        const Camera cam{in(20, 120), in(-3.14, 3.14), in(-1.5, 1.5), {in(-50, 50), in(-50, 50), in(-50, 50)}};
        // Axes at right angles, by a random unit quaternion; sizes from a few millimetres to 30 m.
        double q[4], length = 0;
        for (double& c : q) c = in(-1, 1), length += c * c;
        for (double& c : q) c /= std::sqrt(length);
        const auto [a, b, c, d] = q;
        std::array<Vec, 3> axes{{{1 - 2 * (c * c + d * d), 2 * (b * c + a * d), 2 * (b * d - a * c)},
                                 {2 * (b * c - a * d), 1 - 2 * (b * b + d * d), 2 * (c * d + a * b)},
                                 {2 * (b * d + a * c), 2 * (c * d - a * b), 1 - 2 * (b * b + c * c)}}};
        for (Vec& v : axes) {
            const double size = std::exp(in(std::log(.005), std::log(30.)));
            v = {v.x * size, v.y * size, v.z * size};
        }
        const double reach = std::exp(in(std::log(.5), std::log(200.)));
        const Clip box = Project(cam, axes, {cam.eye.x + in(-reach, reach), cam.eye.y + in(-reach, reach), cam.eye.z + in(-reach, reach)});
        const Box verdict = Of(box);
        ++verdicts[static_cast<int>(verdict)];
        // Rounding may decide for a box right at a limit: those are left out.
        if (n % 10 == 0 && Of(box, MinPixels * .99) == verdict && Of(box, MinPixels * 1.01) == verdict &&
            std::abs(Look(box).near_w - .01) > .001 && !SameTurned(box)) {
            first(turned, "random: half axes turned", box, "the same for every order and sign");
        }
        if (verdict != Box::Measure) continue;
        const Shape s = Look(box);
        least = std::min({least, s.width, s.height});
        if (!(s.near_w > 0)) first(behind, "random: a corner behind the camera", box, "Near");
        else if (std::min(s.width, s.height) < MinPixels - .05) first(small, "random: shows too little", box, "Small or Edge");
        else if (s.area == 0) first(outside, "random: wholly outside", box, "Edge");
        else if (s.near_clipped) first(clipped, "random: cut by the near plane", box, "Near");
    }
    std::printf("%d random boxes: %d Measure, %d Near, %d Small, %d Edge; least shown of a measured one %.3f pixels\n",
                boxes, verdicts[0], verdicts[1], verdicts[2], verdicts[3], least);
    std::printf("  measured wrongly: %d behind the camera, %d too small, %d wholly outside, %d cut by the near plane; %d changed by turning\n",
                behind, small, outside, clipped, turned);
    for (const int count : verdicts) assert(count > boxes / 1000); // the boxes try every rule
}
} // namespace

int main() {
    Counters();
    Boxes();
    Random();
    if (failures) {
        std::printf("FAILED: %d\n", failures);
        return 1;
    }
    std::printf("PASS\n");
}
