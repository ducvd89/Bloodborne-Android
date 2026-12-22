// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <span>

#include "shader/v2/decode/common.h"
#include "shader/v2/decode/extra.h"

namespace GcnV2 {

bool GetDppOperation(const Dpp& dpp, DppOperation& operation) noexcept {
    const auto make = [&dpp, &operation](DppCtrl op, u16 value) {
        operation = DppOperation{op, value, bool(dpp.bc), u8(dpp.row_mask), u8(dpp.bank_mask)};
        return true;
    };
    if (dpp.dpp_ctrl < 0x100) {
        return make(DppCtrl::DppQuadPerm, u16(dpp.dpp_ctrl & 0xFF));
    }
    if (dpp.dpp_ctrl >= 0x101 && dpp.dpp_ctrl < 0x110) {
        return make(DppCtrl::DppRowShl, u16(dpp.dpp_ctrl & 0xF));
    }
    if (dpp.dpp_ctrl >= 0x111 && dpp.dpp_ctrl < 0x120) {
        return make(DppCtrl::DppRowShr, u16(dpp.dpp_ctrl & 0xF));
    }
    if (dpp.dpp_ctrl >= 0x121 && dpp.dpp_ctrl < 0x130) {
        return make(DppCtrl::DppRowRor, u16(dpp.dpp_ctrl & 0xF));
    }
    if (dpp.dpp_ctrl == u32(DppCtrl::DppRowMirror)) {
        return make(DppCtrl::DppRowMirror, 0);
    }
    if (dpp.dpp_ctrl == u32(DppCtrl::DppRowHalfMirror)) {
        return make(DppCtrl::DppRowHalfMirror, 0);
    }
    return false;
}

bool ReadDpp(Inst& inst, std::span<const u8> code, size_t& offset) {
    if (inst.src[0].field != OperandField::Dpp) {
        return true;
    }
    if (offset + 4 > code.size()) {
        return false;
    }
    const u32 word = u32(code[offset]) | (u32(code[offset + 1]) << 8) |
                     (u32(code[offset + 2]) << 16) | (u32(code[offset + 3]) << 24);
    offset += 4;
    inst.length += 4;
    const auto dpp = ControlOf<Dpp>(word);
    inst.src[0].field = OperandField::VectorGPR;
    inst.src[0].code = dpp.src0;
    inst.src[0].input_modifier.abs |= bool(dpp.src0_abs);
    inst.src[0].input_modifier.neg |= bool(dpp.src0_neg);
    inst.src[1].input_modifier.abs |= bool(dpp.src1_abs);
    inst.src[1].input_modifier.neg |= bool(dpp.src1_neg);
    DppOperation operation;
    if (!GetDppOperation(dpp, operation)) {
        return false;
    }
    inst.src[0].dpp = operation;
    return true;
}

} // namespace GcnV2
