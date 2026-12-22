// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeVOP3P(Inst& inst, u64 word) {
    SetOpcode(inst, Encoding::VOP3P, Bits(word, 16, 22));
    for (u32 i = 0; i < 3; ++i) {
        SetSource(inst.src[i], Bits(word, 32 + 9 * i, 40 + 9 * i));
    }
    Set(inst.dst[0], OperandField::VectorGPR, Bits(word, 0, 7));
    const auto control = ControlOf<InstControlVOP3P>(word);
    inst.control.vop3p = control;
    for (u32 i = 0; i < 3; ++i) {
        auto& src = inst.src[i];
        src.input_modifier.neg |= bool(control.neg & (1u << i));
        src.input_modifier.neg_hi |= bool(control.neg_hi & (1u << i));
        src.op_sel.op_sel |= bool(control.op_sel & (1u << i));
        src.op_sel.op_sel_hi |= control.GetOpSelHi(int(i));
    }
    inst.dst[0].output_modifier.clamp = control.clamp;
}

} // namespace GcnV2
