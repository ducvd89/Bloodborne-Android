// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstring>
#include <span>

#include "shader/v2/decode/extra.h"
#include "shader/v2/decode/table.h"

namespace GcnV2 {

bool ReadLiteral(Inst& inst, Encoding encoding, std::span<const u8> code, size_t& offset) {
    const bool extra = (encoding == Encoding::SOPK && IsOpcode(inst, "S_SETREG_IMM32_B32")) ||
                       (encoding == Encoding::VOP2 && (IsOpcode(inst, "V_MADMK_F32") ||
                                                       IsOpcode(inst, "V_MADAK_F32")));
    if (extra) {
        if (offset + 4 > code.size() || inst.src_count >= MaxSrcCount) {
            return false;
        }
        auto& src = inst.src[inst.src_count++];
        src.field = OperandField::LiteralConst;
        src.type = FormatOf(encoding, inst.opcode).src_type;
        src.code = u32(code[offset]) | (u32(code[offset + 1]) << 8) |
                   (u32(code[offset + 2]) << 16) | (u32(code[offset + 3]) << 24);
        offset += 4;
        inst.length += 4;
        return true;
    }
    // The old decoder searches every source slot, not only the format's src_count: SMRD puts
    // its offset register in src[1] and that slot can hold LiteralConst (offset 0xFF).
    for (u32 i = 0; i < MaxSrcCount; ++i) {
        auto& src = inst.src[i];
        if (src.field != OperandField::LiteralConst) {
            continue;
        }
        if (offset + 4 > code.size()) {
            return false;
        }
        src.code = u32(code[offset]) | (u32(code[offset + 1]) << 8) |
                   (u32(code[offset + 2]) << 16) | (u32(code[offset + 3]) << 24);
        offset += 4;
        inst.length += 4;
        break;
    }
    return true;
}

} // namespace GcnV2
