// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeSOPP(Inst& inst, u32 word) {
    inst.opcode = Bits(word, 16, 22);
    inst.control.sopp = ControlOf<InstControlSOPP>(word);
}

} // namespace GcnV2
