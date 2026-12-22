// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: helpers shared by the per-encoding decoders.
#pragma once

#include <array>
#include <cstring>
#include <string_view>

#include "shader/v2/decode/isa.h"
#include "shader/v2/decode/table.h"

namespace GcnV2 {

/// Sets the opcode number and its table name (the decoders' special cases use the name).
inline void SetOpcode(Inst& inst, Encoding encoding, u32 number) {
    inst.encoding = encoding;
    inst.opcode = number;
    inst.name = NameOf(encoding, number).data();
}

/// Bits [first, last] of `value`.
template <typename T>
constexpr u32 Bits(T value, u32 first, u32 last) {
    return u32((value >> first) & ((T{1} << (last - first + 1)) - 1));
}

/// A source register operand (VGPR codes are 256..511 in 9-bit fields).
inline void SetSource(InstOperand& operand, u32 code) {
    operand.field = FieldOf(code);
    operand.code = operand.field == OperandField::VectorGPR ? code - VectorGPRMin : code;
}

inline void Set(InstOperand& operand, OperandField field, u32 code) {
    operand.field = field;
    operand.code = code;
}

/// VOPC (and VOP2 VOP3B) results go to VCC, kept as the second destination as in VOP3.
inline void SetVccDestination(Inst& inst) {
    inst.dst[1].field = OperandField::VccLo;
    inst.dst[1].type = ScalarType::Uint64;
    inst.dst[1].code = u32(OperandField::VccLo);
}

inline float OutputMultiplier(u32 omod) {
    constexpr std::array multipliers{0.f, 2.0f, 4.0f, 0.5f};
    return multipliers[omod & 3];
}

template <typename Control, typename Raw>
Control ControlOf(Raw raw) {
    Control control;
    static_assert(sizeof(Control) <= sizeof(Raw));
    std::memcpy(&control, &raw, sizeof(Control));
    return control;
}

/// Whether `inst` is one of the VOP3B instructions that also write a scalar carry/VCC.
inline bool IsVop3B(const Inst& inst) {
    const std::string_view name = inst.name;
    return name == "V_ADD_I32" || name == "V_ADDC_U32" || name == "V_SUB_I32" ||
           name == "V_SUBB_U32" || name == "V_SUBREV_I32" || name == "V_SUBBREV_U32" ||
           name == "V_DIV_SCALE_F32" || name == "V_DIV_SCALE_F64" ||
           name == "V_MAD_U64_U32" || name == "V_MAD_I64_I32";
}

} // namespace GcnV2
