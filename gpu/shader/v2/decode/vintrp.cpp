// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeVINTRP(Inst& inst, u32 word) {
    SetOpcode(inst, Encoding::VINTRP, Bits(word, 16, 17));
    Set(inst.src[0], OperandField::VectorGPR, Bits(word, 0, 7));
    Set(inst.dst[0], OperandField::VectorGPR, Bits(word, 18, 25));
    inst.dst_count = 1;
    inst.control.vintrp = ControlOf<InstControlVINTRP>(word);
}

} // namespace GcnV2
