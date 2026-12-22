// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <initializer_list>

#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

void DecodeDS(Inst& inst, u64 word) {
    const u32 op = Bits(word, 18, 25);
    SetOpcode(inst, Encoding::DS, op);
    Set(inst.src[0], OperandField::VectorGPR, Bits(word, 32, 39));
    Set(inst.src[1], OperandField::VectorGPR, Bits(word, 40, 47));
    Set(inst.src[2], OperandField::VectorGPR, Bits(word, 48, 55));
    Set(inst.dst[0], OperandField::VectorGPR, Bits(word, 56, 63));
    inst.dst_count = 1;
    auto& ds = inst.control.ds;
    ds = ControlOf<InstControlDS>(word);
    const auto is = [op](std::initializer_list<u32> opcodes) {
        for (const u32 candidate : opcodes) {
            if (candidate == op) {
                return true;
            }
        }
        return false;
    };
    const auto& format = FormatOf(Encoding::DS, op);
    ds.dual = is({14, 46, 55, 78, 110, 119});
    ds.sign = format.src_type == ScalarType::Sint32;
    ds.relative = op >= 128 && op <= 211;
    ds.stride = is({15, 47, 56, 79, 111, 120});
    if (is({30, 57, 58})) {
        ds.size = 1;
    } else if (is({31, 59, 60})) {
        ds.size = 2;
    } else {
        switch (format.src_type) {
        case ScalarType::Sint32:
        case ScalarType::Uint32:
            ds.size = 4;
            break;
        case ScalarType::Sint64:
        case ScalarType::Uint64:
            ds.size = 8;
            break;
        default:
            ds.size = 0;
            break;
        }
    }
}

} // namespace GcnV2
