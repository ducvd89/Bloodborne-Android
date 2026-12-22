// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the generated opcode/format table (gpu/gcn/isa_table.inc).
#pragma once

#include <string_view>

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

/// The format of opcode number `number` in `encoding` (all Undefined for unknown ones).
const InstFormat& FormatOf(Encoding encoding, u32 number) noexcept;

/// The opcode name in this encoding (the VOP3 form of a VOP1/VOP2/VOPC instruction keeps the
/// name of its native encoding). "?" for an unknown number.
std::string_view NameOf(Encoding encoding, u32 number) noexcept;

/// Whether `name` is the instruction's name (one string comparison; special cases only).
inline bool IsOpcode(const Inst& inst, std::string_view name) noexcept {
    return name == inst.name;
}

} // namespace GcnV2
