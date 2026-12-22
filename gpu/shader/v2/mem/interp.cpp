// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: VINTRP. The attribute index and channel come from the
// instruction; V_INTERP_P1_F32 uses the first barycentric partial, V_INTERP_P2_F32 the second
// and the previous value in VDST, V_INTERP_MOV_F32 one of P10/P20/P0 selected by its source.
#include <string_view>

#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitInterpInst(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    MemInfo info;
    info.kind = MemKind::Interp;
    info.space = MemSpace::Interp;
    info.access = MemRead;
    info.attr = u8(inst.control.vintrp.attr);
    info.chan = u8(inst.control.vintrp.chan);
    std::vector<u32> args;
    info.interp_source = u8(inst.src[0].code);
    if (name == "V_INTERP_MOV_F32") {
        info.interp_mode = 2;
        args.push_back(Const32(inst.src[0].code));
    } else if (name == "V_INTERP_P2_F32") {
        info.interp_mode = 1;
        info.address_arg = 0;
        args.push_back(ReadVgprDword(*this, inst.src[0].code));
        // The interpolation is accumulated into the previous VDST value.
        args.push_back(ReadVgprDword(*this, inst.dst[0].code));
    } else {
        info.interp_mode = 0;
        info.address_arg = 0;
        args.push_back(ReadVgprDword(*this, inst.src[0].code));
        // P1 leaves VDST untouched when the host interpolates (vector_interpolation.cpp).
        args.push_back(ReadVgprDword(*this, inst.dst[0].code));
    }
    const u32 value = AddMemory(inst, info, args, Type::B32, false);
    DefineVar(VariableId(VarKind::Vgpr, inst.dst[0].code), value);
}

} // namespace GcnV2::Ir
