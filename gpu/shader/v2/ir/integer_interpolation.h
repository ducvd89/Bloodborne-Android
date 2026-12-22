// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the Pascal integer-interpolation fix. An integer attribute sent through a
// smooth float varying (Bloodborne's instance index) is interpolated exactly by AMD hardware and
// not by NVIDIA's; a truncation of 0.99999994 then yields 0 on part of the triangle and the
// object flickers (coffins on the bridge, shadPS4 PR 1644). A host without barycentrics cannot
// interpolate the attribute itself, so the truncation of the interpolated float is scaled by
// 1 + 2^-16 first: the exact integer is restored and every other value moves by far less than a
// pixel's gradient (the old backend's interpolated_integer_pass).
#pragma once

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

/// Inserts the scale before every truncation whose argument is an interpolated fragment input
/// (through the bit-preserving Bitcast/Copy chain). Returns the number of truncations patched.
[[nodiscard]] u32 ApplyIntegerInterpolationFix(Program& program);

} // namespace GcnV2::Ir
