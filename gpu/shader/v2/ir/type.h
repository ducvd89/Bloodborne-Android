// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: value types of the SSA IR. A machine register always stores
// raw bits (b32/b64); f32/f16/u1 values appear between instructions and are converted with
// explicit Bitcast/ZeroExtend nodes, so a register's SSA value has one storage type.
#pragma once

#include "common/types.h"

namespace GcnV2::Ir {

enum class Type : u8 {
    Undefined,
    U1,  ///< a per-lane predicate (compare result, SCC)
    B32, ///< 32 raw bits: an SGPR/VGPR, a mask half, an integer
    B64, ///< 64 raw bits: VCC/EXEC, an SGPR/VGPR pair, a 64-bit integer
    F16, ///< one half-precision value in the low 16 bits
    F32,
    F64,
};

/// Bits carried by a value of `type` (0 for Undefined).
[[nodiscard]] u32 BitWidth(Type type) noexcept;

/// Whether arithmetic on `type` is floating point.
[[nodiscard]] bool IsFloat(Type type) noexcept;

/// The raw bits of a register or a mask; `U1` stays `U1`.
[[nodiscard]] Type StorageType(Type type) noexcept;

/// "u1", "b32", "b64", "f16", "f32", "f64".
[[nodiscard]] const char* TypeName(Type type) noexcept;

} // namespace GcnV2::Ir
