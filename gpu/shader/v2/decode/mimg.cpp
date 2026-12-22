// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"
#include "shader/v2/decode/mimg_modifiers.h"

namespace GcnV2 {

void DecodeMIMG(Inst& inst, u64 word) {
    SetOpcode(inst, Encoding::MIMG, Bits(word, 18, 24));
    Set(inst.src[0], OperandField::VectorGPR, Bits(word, 32, 39));
    Set(inst.src[2], OperandField::ScalarGPR, Bits(word, 48, 52));
    Set(inst.src[3], OperandField::ScalarGPR, Bits(word, 53, 57));
    Set(inst.dst[0], OperandField::VectorGPR, Bits(word, 40, 47));
    inst.control.mimg = ControlOf<InstControlMIMG>(word);
    inst.control.mimg.mod = MimgModifiersOf(inst.name);
}

} // namespace GcnV2
