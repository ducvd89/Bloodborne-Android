// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeSOP2(Inst& inst, u32 word) {
    inst.opcode = Bits(word, 23, 29);
    SetSource(inst.src[0], Bits(word, 0, 7));
    SetSource(inst.src[1], Bits(word, 8, 15));
    Set(inst.dst[0], FieldOf(Bits(word, 16, 22)), Bits(word, 16, 22));
    inst.dst_count = 1;
}

void DecodeSOPK(Inst& inst, u32 word) {
    inst.opcode = Bits(word, 23, 27);
    Set(inst.dst[0], FieldOf(Bits(word, 16, 22)), Bits(word, 16, 22));
    inst.dst_count = 1;
    inst.control.sopk = ControlOf<InstControlSOPK>(word);
}

} // namespace GcnV2
