// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/format.h"

#include "shader/v2/decode/common.h"
#include "shader/v2/decode/encoding.h"
#include "shader/v2/decode/table.h"

namespace GcnV2 {

bool ApplyFormat(Inst& inst, Encoding encoding) {
    const auto& format = FormatOf(encoding, inst.opcode);
    if (format.src_type == ScalarType::Undefined || format.dst_type == ScalarType::Undefined) {
        return false;
    }
    inst.encoding = encoding;
    inst.name = NameOf(encoding, inst.opcode).data();
    inst.format = format;
    inst.src_count = format.src_count;
    inst.length = EncodingLength(encoding);
    for (u32 i = 0; i < inst.src_count; ++i) {
        if (inst.src[i].type == ScalarType::Undefined) {
            inst.src[i].type = format.src_type;
        }
    }
    if (inst.dst_count == 2 && inst.dst[1].type == ScalarType::Undefined) {
        inst.dst[1].type = ScalarType::Uint64; // VOP3B's scalar destination
    }
    if (inst.dst_count >= 1 && inst.dst[0].type == ScalarType::Undefined) {
        inst.dst[0].type = format.dst_type;
    }
    return true;
}

void FixOperandTypes(Inst& inst) {
    if (IsOpcode(inst, "V_MAD_U64_U32")) {
        inst.src[2].type = ScalarType::Uint64;
    } else if (IsOpcode(inst, "V_MAD_I64_I32")) {
        inst.src[2].type = ScalarType::Sint64;
    } else if (IsOpcode(inst, "V_ADDC_U32")) {
        inst.src[2].type = ScalarType::Uint64;
    } else if (IsOpcode(inst, "IMAGE_GATHER4_C") || IsOpcode(inst, "IMAGE_GATHER4_C_O")) {
        inst.src[0].type = ScalarType::Any;
    }
}

} // namespace GcnV2
