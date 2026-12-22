// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeSMRD(Inst& inst, u32 word) {
    const u32 op = Bits(word, 22, 26);
    inst.opcode = op;
    Set(inst.src[0], OperandField::ScalarGPR, Bits(word, 9, 14));
    Set(inst.dst[0], OperandField::ScalarGPR, Bits(word, 15, 21));
    inst.dst_count = 1;
    auto& smrd = inst.control.smrd;
    smrd = ControlOf<InstControlSMRD>(word);
    if (op <= 4) {
        smrd.count = 1 << op;
    } else if (op >= 8 && op <= 12) {
        smrd.count = 1 << (op - 8);
    }
    if (!smrd.imm) {
        // The offset is a register.
        const u32 code = smrd.offset;
        inst.src[1].field = FieldOf(code);
        inst.src[1].type = ScalarType::Uint32;
        inst.src[1].code = code;
    }
}

} // namespace GcnV2
