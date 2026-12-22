// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeVOP1(Inst& inst, u32 word) {
    SetOpcode(inst, Encoding::VOP1, Bits(word, 9, 16));
    const u32 vdst = Bits(word, 17, 24);
    SetSource(inst.src[0], Bits(word, 0, 8));
    Set(inst.dst[0], OperandField::VectorGPR, vdst);
    inst.dst_count = 1;
    if (IsOpcode(inst, "V_READFIRSTLANE_B32")) {
        inst.dst[0].field = FieldOf(vdst);
        inst.dst[0].type = ScalarType::Uint32;
    }
}

void DecodeVOP2(Inst& inst, u32 word) {
    SetOpcode(inst, Encoding::VOP2, Bits(word, 25, 30));
    const u32 vsrc1 = Bits(word, 9, 16);
    const u32 vdst = Bits(word, 17, 24);
    SetSource(inst.src[0], Bits(word, 0, 8));
    Set(inst.src[1], OperandField::VectorGPR, vsrc1);
    Set(inst.dst[0], OperandField::VectorGPR, vdst);
    inst.dst_count = 1;
    if (IsOpcode(inst, "V_READLANE_B32")) {
        // The lane is a scalar operand, the result a scalar register.
        inst.src[1].field = FieldOf(vsrc1);
        inst.dst[0].field = FieldOf(vdst);
        inst.dst[0].type = ScalarType::Uint32;
    } else if (IsOpcode(inst, "V_WRITELANE_B32")) {
        inst.src[1].field = FieldOf(vsrc1);
    } else if (IsVop3B(inst)) {
        SetVccDestination(inst);
    }
}

} // namespace GcnV2
