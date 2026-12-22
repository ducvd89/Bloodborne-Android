// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: phi insertion at iterated dominance frontiers.
#pragma once

#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

/// Inserts one phi per (variable, block) where definitions meet. `def_blocks[var]` lists the
/// CFG blocks that write the variable. The phi values are appended to Program::blocks and have
/// Entry kinds until the renamer fixes their types/incoming values.
u32 InsertPhis(const Cfg::Program& cfg, Program& program,
               const std::vector<std::vector<u32>>& def_blocks,
               const std::vector<std::vector<u32>>& frontier);

} // namespace GcnV2::Ir
