// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: dominators and post-dominators of the CFG. The virtual exit node
// (Program::exit) represents the end of the program; loops that never reach it have no
// post-dominator (NoBlock).
#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"

namespace GcnV2::Cfg {

struct Dominators {
    std::vector<u32> idom;     ///< immediate dominator (entry: itself, unreachable: NoBlock)
    std::vector<u32> pd;       ///< immediate post-dominator (exit: itself, no exit path: NoBlock)
    std::vector<u32> depth;    ///< depth in the dominator tree
    std::vector<u32> pd_depth; ///< depth in the post-dominator tree
    std::vector<u8> reachable;
    std::vector<u8> post_reachable;
    u32 exit = 0;

    [[nodiscard]] bool Dominates(u32 a, u32 b) const;
    [[nodiscard]] bool PostDominates(u32 a, u32 b) const;
};

struct DomError {
    std::string message;
};

/// Computes both trees in two passes over the same iterative algorithm (Cooper, Harvey,
/// Kennedy). Unreachable blocks get NoBlock and are skipped by the loop analysis.
[[nodiscard]] bool ComputeDominators(const Program& program, Dominators& out,
                                     DomError* error = nullptr);

} // namespace GcnV2::Cfg
