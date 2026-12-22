// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeVOPC(Inst& inst, u32 word) {
    SetOpcode(inst, Encoding::VOPC, Bits(word, 17, 24));
    SetSource(inst.src[0], Bits(word, 0, 8));
    Set(inst.src[1], OperandField::VectorGPR, Bits(word, 9, 16));
    SetVccDestination(inst);
}

} // namespace GcnV2
