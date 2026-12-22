// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: conservative static analysis of 64-lane wave dependencies.
// A program is eligible for Wave32 execution (BB_V2_AUTO_WAVE32=1) only when it is strictly
// lane-independent and uses no subgroup collectives, wave-mask values (EXEC/VCC/Ballot),
// cross-lane swizzles, GDS wave ops, state-machine CFG fallback, or compute LDS/barriers.
#pragma once

#include "common/types.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2::Plan {

/// Returns true when the translated program or its resource plan may depend on a 64-lane
/// wavefront, and false only when every operation in the program is provably independent of the
/// subgroup width (safe to compile and execute with requiredSubgroupSize = 32).
[[nodiscard]] bool RequiresWave64(const Ir::Program& program, const Plan& plan,
                                  Spirv::Stage stage) noexcept;

} // namespace GcnV2::Plan

namespace GcnV2 {
using Plan::RequiresWave64;
} // namespace GcnV2
