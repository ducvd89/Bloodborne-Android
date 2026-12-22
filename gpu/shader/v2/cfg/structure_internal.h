// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the two structuring paths (structured tree and whole-function state
// machine), shared between structure.cpp and their implementation files.
#pragma once

#include <string>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"

namespace GcnV2::Cfg {

struct StructureStats {
    u32 ifs = 0;
    u32 loops = 0;
    u32 breaks = 0;
    u32 continues = 0;
};

/// The structured path. False leaves a partial tree in `root`; the caller must discard it and
/// use the state machine. `reason` explains the first block that did not fit.
[[nodiscard]] bool BuildStructured(const Program& program, const Dominators& dominators,
                                   const LoopInfo& loops, Node& root, StructureStats& stats,
                                   std::string& reason);

/// Covers every reachable block exactly once as a case of a dispatch loop. This is always
/// possible and is the fallback for irreducible or non-single-entry flow.
void BuildStateMachine(const Program& program, Node& root);

} // namespace GcnV2::Cfg
