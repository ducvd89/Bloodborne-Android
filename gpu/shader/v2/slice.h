// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, runtime slice 1: the program-only part of the ABI adapter's gate. It
// accepts exactly the VS/PS programs whose translated form needs nothing from the draw except
// the user-data block: no descriptors at all, the interpolation forms the emitter models
// (smooth/no-perspective with the centroid/sample auxiliaries and the flat V_INTERP_MOV read;
// a non-flat per-vertex MOV is refused by the emitter), contiguous EXP masks (the generator
// compacts enabled components, which is
// only equivalent when the mask starts at bit 0), no compressed exports and no POS1..3 system
// outputs whose meaning is draw state.
#pragma once

#include <string>

#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2::Slice {

/// Empty `reason` when the program fits the slice; otherwise a short class name for the stats.
[[nodiscard]] bool ProgramCompatible(const Ir::Program& program, const Plan::Plan& plan,
                                     Spirv::Stage stage, std::string& reason);

} // namespace GcnV2::Slice
