// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

void DecodeSOP2(Inst& inst, u32 word);
void DecodeSOPK(Inst& inst, u32 word);
void DecodeSOP1(Inst& inst, u32 word);
void DecodeSOPC(Inst& inst, u32 word);
void DecodeSOPP(Inst& inst, u32 word);
void DecodeSMRD(Inst& inst, u32 word);
void DecodeVOP1(Inst& inst, u32 word);
void DecodeVOP2(Inst& inst, u32 word);
void DecodeVOPC(Inst& inst, u32 word);
void DecodeVOP3(Inst& inst, u64 word);
void DecodeVOP3P(Inst& inst, u64 word);
void DecodeVINTRP(Inst& inst, u32 word);
void DecodeMUBUF(Inst& inst, u64 word);
void DecodeMTBUF(Inst& inst, u64 word);
void DecodeMIMG(Inst& inst, u64 word);
void DecodeDS(Inst& inst, u64 word);
void DecodeEXP(Inst& inst, u64 word);

} // namespace GcnV2
