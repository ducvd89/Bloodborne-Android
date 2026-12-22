// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: eliminate Op::Ballot and 64-bit mask combinators for per-lane predicates
// whose transitive uses are all local (LaneMask, LaneSelect).
#pragma once

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

/// Rewrites `Op::Ballot` and 64-bit bitwise mask combinators (`And`, `Or`, `Xor`, `Not`, `Copy`,
/// `Bitcast`, `Phi`) whose transitive consumers are strictly per-lane (`Op::LaneMask` or
/// `Op::LaneSelect` condition without `FlagRegionMerge`) into `Type::U1` predicates and
/// `Op::Select`. Masks with any wave-wide or non-local consumer are left untouched.
void EliminateLocalBallots(Program& program);

} // namespace GcnV2::Ir
