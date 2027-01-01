// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone CPU regression checks: no game, Vulkan device or window required.
#include <array>
#include <cassert>
#include <cmath>
#include <cstdio>
#include <limits>
#include "gpu/shadps4/video_core/renderer_vulkan/motion_history.h"

using namespace Vulkan::Motion;

int main() {
    const std::array<uint16_t, 5> indices{1000, 1007, 1002, 1007, UINT16_MAX};
    const auto range = IndexedRange(std::span(indices), -900, true);
    assert(range.first == 100 && range.count == 8);
    assert(IndexedRange(std::span(indices), -1001, true).count == 0);
    assert(IndexedRange(std::span(indices), 0, false).count == 64536);
    const std::array<uint32_t, 3> large{100000, 100003, UINT32_MAX};
    assert(IndexedRange(std::span(large), 7, true).count == 4);
    assert(IndexedRange(std::span(large), INT32_MAX, true).count == 0);
    const std::array<uint16_t, 1> restart{UINT16_MAX};
    assert(IndexedRange(std::span(restart), 0, true).count == 0);
    assert(IndexedRange(std::span<const uint16_t>{}, 0, false).count == 0);

    Draw draw{.shader = 1, .geometry = 2, .indices = 3, .topology = 4,
              .index_count = 5, .instances = 2, .first_instance = 100,
              .vertices = range};
    History history(32);
    history.NextFrame();
    const auto first = history.Prepare(draw);
    const auto duplicate = history.Prepare(draw);
    assert(first.store && !first.load && first.first_vertex == 100);
    assert(first.first_instance == 100 && first.instances == 2);
    assert(duplicate.store == first.store + 16); // shared geometry, different draw
    assert(history.Used() == 32); // firstInstance must NOT multiply the allocation
    assert(!history.Prepare(draw).store && history.stats.exhausted == 1);
    history.NextFrame();
    const auto next = history.Prepare(draw);
    assert(next.load == first.store && next.store != first.store);
    assert(history.Prepare(draw).load == duplicate.store);
    history.NextFrame(); // a missing frame invalidates the match
    history.NextFrame();
    assert(!history.Prepare(draw).load);

    // A changed index buffer may reference formerly unused holes inside the same min/max.
    // Do not accept that history merely because its addresses/counts stayed the same.
    history.NextFrame();
    auto changed = draw;
    changed.topology++;
    assert(!history.Prepare(changed).load);
    changed = draw;
    changed.first_instance++;
    assert(!history.Prepare(changed).load);
    history.NextFrame();
    changed = draw;
    changed.vertices.first++;
    assert(!history.Prepare(changed).load);

    History overflow(32);
    draw.vertices.first = 0;
    draw.vertices.count = INT32_MAX;
    draw.instances = UINT32_MAX;
    draw.first_instance = 0;
    assert(!overflow.Prepare(draw).store);
    assert(overflow.stats.exhausted == 1);
    draw.first_instance = 10;
    assert(!overflow.Prepare(draw).store && overflow.stats.invalid == 1);
    draw.first_instance = 0;
    draw.vertices.first = INT32_MAX;
    draw.vertices.count = 2;
    assert(!overflow.Prepare(draw).store && overflow.stats.invalid == 2);

    // Small skeletons: history only while the bone palette changes (weapon spinning).
    History gated(1024);
    const History::GateKey weapon{.shader = 7, .index_count = 3, .instances = 1};
    const auto frame = [&](uint64_t palette) {
        gated.NextFrame();
        return gated.Moving(weapon, palette);
    };
    assert(!gated.Moving(weapon, 1) && gated.stats.still == 1); // first sight
    assert(!frame(1));                    // same bones: camera motion
    assert(frame(2) && frame(3));         // spinning
    assert(!frame(3));                    // stopped
    gated.NextFrame();
    gated.NextFrame();
    assert(!gated.Moving(weapon, 4));     // after a skipped frame: no comparison
    assert(!gated.Moving(weapon, 5));     // second occurrence of the same draw
    // a5bdf0c: the object moved while its palette stayed the same (a rider, a carried corpse):
    // that is motion, but only when its anchor is still near (else another object took its place).
    History moved_same_palette(1024);
    moved_same_palette.NextFrame();
    moved_same_palette.Moving(weapon, 7, {1, 0, 0, true});
    moved_same_palette.NextFrame();
    assert(moved_same_palette.Moving(weapon, 7, {1.1f, 0, 0, true}));
    moved_same_palette.NextFrame();
    assert(!moved_same_palette.Moving(weapon, 7, {1.1f, 0, 0, true}));
    moved_same_palette.NextFrame();
    assert(!moved_same_palette.Moving(weapon, 8, {9, 0, 0, true})); // jumped: another object
    moved_same_palette.NextFrame();
    assert(!moved_same_palette.Moving(weapon, 8, {9, 0, 0, false})); // no anchor: as before
    // A hat: its bones stand still, its world matrix moves. Another one in its place is no match.
    const float here[12] = {1, 0, 0, 10, 0, 1, 0, 20, 0, 0, 1, 30}, there[12] = {1, 0, 0, 10.2f, 0, 1, 0, 20, 0, 0, 1, 30},
                far_off[12] = {1, 0, 0, 15, 0, 1, 0, 20, 0, 0, 1, 30};
    const Anchor bone{0, 0, 0, true};
    assert(bone.Near(bone.In(nullptr)) && bone.In(here).x == 10 && bone.In(here).z == 30);
    assert(bone.In(here).Near(bone.In(there)) && bone.In(here).Moved(bone.In(there)) && !bone.In(here).Near(bone.In(far_off)));
    assert(ClassifyBuffer(864) == BufferRole::Other && ClassifyBuffer(416) == BufferRole::Other);
    assert(ClassifyBuffer(96) == BufferRole::SmallSkeleton &&
           ClassifyBuffer(384) == BufferRole::SmallSkeleton);
    assert(ClassifyBuffer(656) == BufferRole::Skeleton && ClassifyBuffer(64) == BufferRole::Other);

    // Index ranges: reused between full scans, rescanned every Revalidate frames, trimmed.
    IndexRangeCache ranges;
    uint32_t scans = 0;
    const IndexRangeCache::Key mesh{.address = 0x1000, .count = 3, .index_size = 2};
    const auto scan = [&] {
        ++scans;
        return IndexRangeCache::Result{{4, 3}, 99};
    };
    assert(ranges.Get(mesh, 0, scan).topology == 99 && scans == 1);
    assert(ranges.Get(mesh, IndexRangeCache::Revalidate - 1, scan).range == (VertexRange{4, 3}));
    assert(scans == 1);
    ranges.Get(mesh, IndexRangeCache::Revalidate, scan);
    assert(scans == 2);
    ranges.Trim(IndexRangeCache::Revalidate + IndexRangeCache::Unused + 1);
    assert(ranges.Size() == 0);

    assert(JitterPhases(1920, 1920) == 8);
    assert(JitterPhases(1280, 1920) == 18);
    assert(JitterPhases(960, 1920) == 32);
    assert(JitterPhases(640, 1920) == 72);
    assert(JitterPhases(0, 1920) == 8);

    // FSR mip bias: log2(render / output) - 1 (AMD's table), never positive; offset 0 is the
    // plain ratio.
    const auto about = [](float a, float b) { return std::abs(a - b) < 0.01f; };
    assert(about(UpscalerMipBias(2560, 3840, -1.0f), -1.58f));
    assert(about(UpscalerMipBias(2258, 3840, -1.0f), -1.77f));
    assert(about(UpscalerMipBias(1920, 3840, -1.0f), -2.0f));
    assert(about(UpscalerMipBias(1280, 3840, -1.0f), -2.58f));
    assert(about(UpscalerMipBias(1920, 1920, -1.0f), -1.0f));
    assert(UpscalerMipBias(1920, 1920, 0.0f) == 0.0f && UpscalerMipBias(0, 1920, -1.0f) == 0.0f);
    assert(about(UpscalerMipBias(960, 1920, 0.0f), -1.0f));

    // Camera cuts: view-to-world rows, forward in column 2, position in column 3.
    const std::array<float, 12> camera{1, 0, 0, 10, 0, 1, 0, 2, 0, 0, 1, 5};
    std::array<float, 12> walked = camera;
    walked[3] += 0.2f; // a step of a running character
    std::array<float, 12> turned = camera; // 30 degrees about y
    turned[0] = turned[10] = std::cos(0.5236f);
    turned[2] = std::sin(0.5236f);
    turned[8] = -std::sin(0.5236f);
    std::array<float, 12> jumped = camera;
    jumped[11] += 12.0f;
    std::array<float, 12> broken = camera;
    broken[7] = std::numeric_limits<float>::quiet_NaN();
    assert(MeasureCameraStep(camera, camera).moved == 0.0f &&
           MeasureCameraStep(camera, camera).turned == 0.0f);
    assert(!IsCameraCut(MeasureCameraStep(camera, walked), 2.0f, 45.0f));
    assert(about(MeasureCameraStep(camera, turned).turned, 30.0f));
    assert(!IsCameraCut(MeasureCameraStep(camera, turned), 2.0f, 45.0f));
    assert(IsCameraCut(MeasureCameraStep(camera, turned), 2.0f, 20.0f));
    assert(IsCameraCut(MeasureCameraStep(camera, jumped), 2.0f, 45.0f));
    assert(IsCameraCut(MeasureCameraStep(camera, broken), 2.0f, 45.0f));
    std::puts("Motion history: PASS (ranges, restart, offsets, matching, capacity, gating, index cache, jitter, mip bias, camera cuts)");
}
