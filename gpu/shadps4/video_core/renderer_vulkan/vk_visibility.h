// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the game's visibility tests, answered (BB_CULL_HIDDEN=1).
//
// Bloodborne leaves out groups of objects behind walls. It draws the bounding box of a group
// between two ZPASS_DONE events, reads the samples that passed the depth test some frames later
// (it polls, and starts a test again only after reading its result), and with no more than 10 it
// stops drawing the group until a later test passes. Liverpool used to answer "visible" always.
//
// vk_occlusion.h counts every sample of the stream with queries carried across render passes, and
// the GPU writes the counters into the game's memory. That needs the game's memory in place (not so
// on phones) and turns hoisting off. Here one Vulkan query covers one box draw, inside its render
// pass, and the CPU writes the answer when the GPU is done. The idea of a query per measured draw
// and of plain "visible" answers wherever in doubt is Lantern Engine's (by Awaken,
// https://github.com/Awakenchan/LanternEngine); the code is ours.
//
// Visible in doubt: one sample is enough, and so is a box that is tiny, reaches behind the camera or
// sits at the border of the picture (visibility_rules.h), or an answer that took too long.
#pragma once

#include <memory>
#include <optional>

#include "common/types.h"
#include "video_core/renderer_vulkan/visibility_rules.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {

class Instance;
class Scheduler;

/// Used by the thread recording draws only.
class VisibilityTests {
public:
    /// BB_CULL_HIDDEN=1.
    static bool Wanted();

    VisibilityTests(const Instance& instance, Scheduler& scheduler);
    ~VisibilityTests();

    /// A ZPASS_DONE event for the counters of `blocks` depth blocks: a test begins at its first
    /// counter and ends 8 bytes after it.
    void Event(VAddr address, u32 blocks);

    /// Whether the draws recorded now belong to a test.
    [[nodiscard]] bool Testing() const noexcept {
        return open != 0;
    }

    struct Query {
        vk::QueryPool pool;
        u32 slot;
    };
    /// The query for a draw of the open test. None: it is not measured (the box counts as visible).
    std::optional<Query> Measure(Visibility::Box box);

    /// A draw of the open test that cannot be measured.
    void Unmeasured() noexcept {
        certain = true;
    }

private:
    struct Shared;

    void Begin(VAddr address, u32 blocks);
    void End(VAddr address, u32 blocks);
    void Report();

    Scheduler& scheduler;
    std::shared_ptr<Shared> shared; ///< also held by the answers under way
    VAddr open = 0;                 ///< first counter of the open test
    u64 serial = 0;                 ///< of the open test (Visibility::Mark)
    u64 first_slot = 0, next_slot = 0;
    bool certain = false; ///< visible whatever the queries say
};

} // namespace Vulkan
