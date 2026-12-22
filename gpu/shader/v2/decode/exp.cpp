// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeEXP(Inst& inst, u64 word) {
    SetOpcode(inst, Encoding::EXP, 0);
    for (u32 i = 0; i < 4; ++i) {
        Set(inst.src[i], OperandField::VectorGPR, Bits(word, 32 + 8 * i, 39 + 8 * i));
    }
    inst.control.exp = ControlOf<InstControlEXP>(word);
}

} // namespace GcnV2
