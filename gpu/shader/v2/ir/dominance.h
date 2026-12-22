// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: dominance frontiers for phi placement (Cytron et al.).
#pragma once

#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"

namespace GcnV2::Ir {

/// `frontier[b]` holds the blocks where a definition in `b` needs a phi (reachable blocks only).
void ComputeDominanceFrontier(const Cfg::Program& cfg, const Cfg::Dominators& dominators,
                              std::vector<std::vector<u32>>& frontier);

} // namespace GcnV2::Ir
