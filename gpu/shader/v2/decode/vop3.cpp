// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeVOP3(Inst& inst, u64 word) {
    const u32 op = Bits(word, 17, 25) | (Bits(word, 16, 16) << 9);
    const u32 vdst = Bits(word, 0, 7);
    inst.encoding = Encoding::VOP3;
    inst.opcode = op;
    inst.name = NameOf(Encoding::VOP3, op).data();
    for (u32 i = 0; i < 3; ++i) {
        SetSource(inst.src[i], Bits(word, 32 + 9 * i, 40 + 9 * i));
    }
    Set(inst.dst[0], OperandField::VectorGPR, vdst);
    if (IsVop3B(inst)) {
        // The scalar carry (or VCC) result.
        const u32 sdst = Bits(word, 8, 14);
        inst.dst[1].field = FieldOf(sdst);
        inst.dst[1].type = ScalarType::Uint64;
        inst.dst[1].code = sdst;
    } else if (op >= Vop3Form::VopcFirst && op <= Vop3Form::VopcLast) {
        // Comparisons write a scalar register pair.
        inst.dst[1].field = FieldOf(vdst);
        inst.dst[1].type = ScalarType::Uint64;
        inst.dst[1].code = vdst;
    } else if (IsOpcode(inst, "V_READLANE_B32") || IsOpcode(inst, "V_READFIRSTLANE_B32")) {
        inst.dst[0].field = FieldOf(vdst);
        inst.dst[0].type = ScalarType::Uint32;
    }
    // Two destinations from V_ADD_I32's VOP3 number on to V_DIV_SCALE_F64's (the VOP3B range,
    // and what the numbers between hold).
    constexpr u32 Vop3bFirst = Vop3Form::Vop2First + 37; // V_ADD_I32 in VOP2
    constexpr u32 Vop3bLast = 366;                       // V_DIV_SCALE_F64
    inst.dst_count = op >= Vop3bFirst && op <= Vop3bLast ? 2 : 1;

    const auto control = ControlOf<InstControlVOP3>(word);
    inst.control.vop3 = control;
    auto& output = inst.dst[0].output_modifier;
    if (!IsVop3B(inst)) {
        for (u32 i = 0; i < 3; ++i) {
            inst.src[i].input_modifier.abs |= bool(control.abs & (1u << i));
        }
        output.clamp = control.clmp;
    }
    for (u32 i = 0; i < 3; ++i) {
        inst.src[i].input_modifier.neg |= bool(control.neg & (1u << i));
        inst.src[i].op_sel.op_sel |= bool(control.op_sel & (1u << i));
    }
    inst.dst[0].op_sel.op_sel = (control.op_sel & (1u << 3)) != 0;
    output.multiplier = OutputMultiplier(control.omod);
}

} // namespace GcnV2
