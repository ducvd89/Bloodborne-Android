// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/slice.h"

namespace GcnV2::Slice {

namespace {

bool ContiguousMask(u32 mask) {
    // 0 is an export that writes nothing; otherwise the enabled bits must be 1, 3, 7 or 15 so
    // the generator's compacted source list is the ISA's fixed source per component.
    return mask == 0 || (mask & (mask + 1)) == 0;
}

} // namespace

bool ProgramCompatible(const Ir::Program& program, const Plan::Plan& plan, Spirv::Stage stage,
                       std::string& reason) {
    // The multi-stage configurations translate the copy/export and local programs as
    // Stage::Export/Stage::Local, the hull and domain stages as Stage::Hull/Stage::Domain, and
    // the geometry stage as Stage::Geometry; the slice gate below reads their memory kinds too.
    switch (stage) {
    case Spirv::Stage::Vertex:
    case Spirv::Stage::Fragment:
    case Spirv::Stage::Compute:
    case Spirv::Stage::Export:
    case Spirv::Stage::Local:
    case Spirv::Stage::Geometry:
    case Spirv::Stage::Hull:
    case Spirv::Stage::Domain:
        break;
    default:
        reason = "stage";
        return false;
    }
    // Resources are the runtime binder's gate (render/shader_v2.cpp: BindablePlan): it accepts
    // the descriptor shapes it can rebuild from the user data and refuses the rest.
    if (program.memory_unsupported != 0) {
        reason = "memory_unsupported";
        return false;
    }
    for (const Ir::MemInfo& mem : program.mem) {
        switch (mem.kind) {
        case Ir::MemKind::Export:
            // POS1..3 (13..15) need the draw's PA_CL_VS_OUT_CNTL map; EmitExport refuses them
            // with export_target when the caller passed none, so the module is never guessed.
            if ((mem.flags & Ir::MemCompr) != 0) {
                // A compressed system export has no modeled meaning. A compressed MRT export is
                // emitted as two unpacked 16-bit components per VGPR pair (EmitExport); its mask
                // names the VGPR pairs (bits 0 and 2), so the contiguous-mask rule below does not
                // apply.
                if (mem.exp_target >= 8) {
                    reason = "export_compr";
                    return false;
                }
                break;
            }
            if (mem.exp_target == 8 && (mem.exp_en & 0xE) != 0) {
                reason = "export_mrtz";
                return false;
            }
            if (!ContiguousMask(mem.exp_en)) {
                reason = "export_gap";
                return false;
            }
            break;
        case Ir::MemKind::Interp:
            // P1/P2/MOV are all modeled by the emitter: P2's qualifier is resolved from the
            // draw's barycentric allocation and MOV reads the flat value; a non-flat per-vertex
            // MOV is refused there as interp_pervertex. A module that cannot name its source
            // VGPR is refused with interp_source, so the program gate has no interpolation
            // condition to add.
            break;
        default:
            break;
        }
    }
    reason.clear();
    return true;
}

} // namespace GcnV2::Slice
