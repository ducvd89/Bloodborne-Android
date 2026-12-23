// SPDX-License-Identifier: GPL-3.0-or-later
// A compute queue's counter that went back (gpu/shim/bbport_label_guard.h): what counts as lost.
//   clang++ -std=c++20 -UNDEBUG -Igpu/shim tests/test_label_guard.cpp -o label-guard-test &&
//     ./label-guard-test
#include <cassert>
#include <cstdio>

#include "bbport_label_guard.h"

using namespace BbLabelGuard;

int main() {
    const auto now = []() -> std::uint64_t { return 7; };
    constexpr std::uint64_t Label = 0x1041400030;
    Table t;
    assert(Table::Judge(t.Find(Label), 0, true) == Verdict::Unknown);
    assert(t.Find(0) == nullptr);

    // The freeze: 0x32, 0x33, 0x34 written, 0x33 in memory, the wait is for 0x34.
    for (std::uint32_t v = 0x31; v <= 0x34; ++v) t.Note(Label, v, v, v);
    assert(Table::Judge(t.Find(Label), 0x33, true) == Verdict::Lost);
    // Not lost: the last value is there, or it would not meet the wait (0x35: not submitted yet).
    assert(Table::Judge(t.Find(Label), 0x34, true) == Verdict::Pending);
    assert(Table::Judge(t.Find(Label), 0x33, false) == Verdict::Pending);
    // Reset by the game, or some other value: reported, not written.
    assert(Table::Judge(t.Find(Label), 0, true) == Verdict::Changed);
    assert(Table::Judge(t.Find(Label), 0x32, true) == Verdict::Changed);

    // A flag that goes 0, 1, 0, 1 and one that is always 1 are no counters.
    for (int i = 0; i < 6; ++i) t.Note(0x2000, i & 1, i & 1, 0);
    assert(Table::Judge(t.Find(0x2000), 0, true) == Verdict::Changed);
    for (int i = 0; i < 6; ++i) t.Note(0x3000, 1, 1, 0);
    assert(Table::Judge(t.Find(0x3000), 0, true) == Verdict::Changed);
    // Two counts are not enough, a third is.
    t.Note(0x4000, 0, 0, 0);
    t.Note(0x4000, 1, 1, 0);
    assert(Table::Judge(t.Find(0x4000), 0, true) == Verdict::Changed);
    t.Note(0x4000, 2, 2, 0);
    assert(Table::Judge(t.Find(0x4000), 1, true) == Verdict::Lost);
    // A counter that starts again is no counter until it has counted.
    t.Note(0x4000, 0, 0, 0);
    assert(Table::Judge(t.Find(0x4000), 2, true) == Verdict::Changed);

    // GPU results over the label, beside it and across its end.
    const std::uint32_t data[4] = {1, 0x33, 3, 4};
    t.NoteOverlap(Label - 4, data, 16, now);
    assert(t.Find(Label)->overlaps == 1 && t.Find(Label)->overlap_value == 0x33);
    t.NoteOverlap(Label + 4, data, 16, now);
    t.NoteOverlap(Label - 14, data, 16, now);
    assert(t.Find(Label)->overlaps == 1);

    // The oldest label makes room; nothing of it is left.
    for (std::uint64_t a = 1; a <= 16; ++a) t.Note(0x9000 + a * 16, 5, 5, 0);
    assert(t.Find(Label) == nullptr);
    assert(t.Find(0x9010)->run == 0 && t.Find(0x9010)->overlaps == 0);
    std::printf("label guard: all checks passed\n");
}
