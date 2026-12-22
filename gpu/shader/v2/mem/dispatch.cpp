// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: dispatch of the memory, export and interpolation categories to
// their typed emitters. One machine instruction is counted once, regardless of how many result
// words it defines.
#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

void Emitter::EmitMemory(const GcnV2::Inst& inst) {
    ++program.memory_nodes;
    switch (inst.format.inst_category) {
    case GcnV2::InstCategory::ScalarMemory:
        EmitScalarMemory(inst);
        return;
    case GcnV2::InstCategory::VectorMemory:
        if (inst.encoding == GcnV2::Encoding::MUBUF ||
            inst.encoding == GcnV2::Encoding::MTBUF) {
            EmitBufferMemory(inst);
        } else {
            EmitImageMemory(inst);
        }
        return;
    case GcnV2::InstCategory::DataShare:
        EmitSharedMemory(inst);
        return;
    case GcnV2::InstCategory::VectorInterpolation:
        EmitInterpInst(inst);
        return;
    case GcnV2::InstCategory::Export:
        EmitExportInst(inst);
        return;
    default:
        // The PS4 B96/B128 DS forms have an Undefined category in the table; route by encoding
        // so they are not silently lost.
        switch (inst.encoding) {
        case GcnV2::Encoding::SMRD:
            EmitScalarMemory(inst);
            return;
        case GcnV2::Encoding::MUBUF:
        case GcnV2::Encoding::MTBUF:
            EmitBufferMemory(inst);
            return;
        case GcnV2::Encoding::MIMG:
            EmitImageMemory(inst);
            return;
        case GcnV2::Encoding::DS:
            EmitSharedMemory(inst);
            return;
        case GcnV2::Encoding::EXP:
            EmitExportInst(inst);
            return;
        case GcnV2::Encoding::VINTRP:
            EmitInterpInst(inst);
            return;
        default:
            // A memory instruction this translator does not know how to lower must not become a
            // default-constructed typed node: count it and let ir-check fail the run.
            NoteUnsupported(inst, "memory encoding not lowered");
            ++program.memory_unsupported;
            return;
        }
    }
}

} // namespace GcnV2::Ir
