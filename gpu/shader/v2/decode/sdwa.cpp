// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include <span>

#include "shader/v2/decode/common.h"
#include "shader/v2/decode/extra.h"

namespace GcnV2 {

namespace {

template <typename SdwaWord>
void SetSdwaSources(Inst& inst, SdwaWord sdwa) {
    auto& src0 = inst.src[0];
    src0.field = sdwa.s0 ? FieldOf(sdwa.src0) : OperandField::VectorGPR;
    src0.code = sdwa.src0;
    src0.sdwa_sel = SdwaSelector(sdwa.src0_sel);
    src0.input_modifier.neg = sdwa.src0_neg;
    src0.input_modifier.abs = sdwa.src0_abs;
    src0.input_modifier.sext = sdwa.src0_sext;
    auto& src1 = inst.src[1];
    src1.field = sdwa.s1 ? FieldOf(src1.code) : OperandField::VectorGPR;
    src1.sdwa_sel = SdwaSelector(sdwa.src1_sel);
    src1.input_modifier.neg = sdwa.src1_neg;
    src1.input_modifier.abs = sdwa.src1_abs;
    src1.input_modifier.sext = sdwa.src1_sext;
}

} // namespace

bool ReadSdwa(Inst& inst, Encoding encoding, std::span<const u8> code, size_t& offset) {
    if (inst.src[0].field != OperandField::Sdwa) {
        return true;
    }
    if (offset + 4 > code.size()) {
        return false;
    }
    const u32 word = u32(code[offset]) | (u32(code[offset + 1]) << 8) |
                     (u32(code[offset + 2]) << 16) | (u32(code[offset + 3]) << 24);
    offset += 4;
    inst.src[0].code = word;
    inst.length += 4;
    if (encoding == Encoding::VOPC) {
        const auto sdwa = ControlOf<SdwaVopc>(word);
        SetSdwaSources(inst, sdwa);
        inst.dst[0].field = sdwa.sd ? OperandField::ScalarGPR : OperandField::VccLo;
        inst.dst[0].code = sdwa.sdst;
    } else if (encoding == Encoding::VOP1 || encoding == Encoding::VOP2) {
        const auto sdwa = ControlOf<SdwaVop12>(word);
        SetSdwaSources(inst, sdwa);
        auto& dst = inst.dst[0];
        dst.sdwa_sel = SdwaSelector(sdwa.dst_sel);
        dst.sdwa_dst = SdwaDstUnused(sdwa.dst_u);
        dst.output_modifier.clamp = sdwa.clamp;
        dst.output_modifier.multiplier = OutputMultiplier(sdwa.omod);
    }
    return true;
}

} // namespace GcnV2
