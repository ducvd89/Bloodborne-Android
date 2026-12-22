// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: EXP. Targets 0..7 are MRT exports, 8 depth/stencil/sample mask,
// 12..15 positions, 32..63 parameters. COMPR packs two 16-bit components per source VGPR; DONE
// ends the shader and VM marks the exports of lanes outside EXEC invalid (the fragment discard).
#include <string_view>

#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitExportInst(const GcnV2::Inst& inst) {
    const auto& exp = inst.control.exp;
    MemInfo info;
    info.kind = MemKind::Export;
    info.space = MemSpace::Export;
    info.access = MemWrite;
    info.exp_target = u8(exp.target);
    info.attr = u8(exp.target);
    info.exp_en = u8(exp.en);
    if (exp.compr) {
        info.flags |= MemCompr;
    }
    if (exp.done) {
        info.flags |= MemDone;
    }
    if (exp.vm) {
        info.flags |= MemVm;
    }
    // Only enabled components have source registers: one VGPR each when uncompressed, one VGPR
    // per 16-bit pair when COMPR (src0 = components 0/1, src1 = 2/3). Reading all four would add
    // false SSA dependencies on registers the instruction does not use.
    std::vector<u32> data_codes;
    if (exp.compr) {
        if ((info.exp_en & 1) != 0) {
            data_codes.push_back(inst.src[0].code);
        }
        if ((info.exp_en & 4) != 0) {
            data_codes.push_back(inst.src[1].code);
        }
    } else {
        for (u32 i = 0; i < 4; ++i) {
            if ((info.exp_en & (1u << i)) != 0) {
                data_codes.push_back(inst.src[i].code);
            }
        }
    }
    std::vector<u32> args;
    info.data_arg = 0;
    info.data_words = u8(data_codes.size());
    for (const u32 code : data_codes) {
        args.push_back(ReadVgprDword(*this, code));
    }
    if (exp.vm) {
        // VM makes the export valid only for lanes inside EXEC; the old frontend discards the
        // others at the instruction (frontend/translate/export.cpp:211). The stage is not known
        // here, so the mask travels with the node and the SPIR-V builder decides whether the
        // discard applies (fragments only).
        info.exec_arg = u8(args.size());
        args.push_back(Exec());
    }
    AddMemoryVoid(inst, info, args);
}

} // namespace GcnV2::Ir
