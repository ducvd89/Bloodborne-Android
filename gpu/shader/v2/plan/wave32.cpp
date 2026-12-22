// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/plan/wave32.h"

#include <array>

#include "shader/v2/ir/uses.h"
#include "shim/bb_env.h"

namespace GcnV2::Plan {

bool RequiresWave64(const Ir::Program& program, const Plan& plan,
                    Spirv::Stage stage) noexcept {
    if (program.order_fallback || program.memory_unsupported != 0 ||
        program.alu_unsupported != 0) {
        return true;
    }
    if (plan.swizzle_nodes != 0 || plan.gds_uses != 0) {
        return true;
    }
    // Tessellation stages use LDS as the hardware patch/factor ring lowered per-invocation or
    // per-patch by the backend; compute and other non-tessellation stages using shared memory
    // may rely on implicit 64-lane lockstep or wave-sized workgroup reductions.
    const bool tess_lds = stage == Spirv::Stage::Local || stage == Spirv::Stage::Hull ||
                          stage == Spirv::Stage::Domain;
    if (!tess_lds && plan.shared_uses != 0) {
        return true;
    }

    // BB_V2_AUTO_WAVE32_LOCAL: a vertex/fragment program's EXEC and VCC masks are per-lane
    // predicates. Every mask the IR builds from a compare is an OpGroupNonUniformBallot of that
    // subgroup's lanes, and each consumer tests the lane's own bit, so a 32-lane subgroup sees
    // exactly its 32 lanes' predicates. Splitting a guest wave into two subgroups changes no
    // per-lane result of a read-only program whose only wave-wide effect is its exports. A
    // cross-lane value exchange, a shared-memory lockstep or a lane count still needs the guest
    // 64-lane wave, as do tessellation/geometry (their patches and rings are wave-sized) and
    // compute.
    const bool local = (stage == Spirv::Stage::Fragment || stage == Spirv::Stage::Vertex) &&
                       bb_env_on("BB_V2_AUTO_WAVE32_LOCAL") != 0;
    // A compare builds a mask through LaneMask+And+Ballot (vopc.cpp). Splitting the guest wave
    // in two makes each 32-lane subgroup its own wave with its own SGPRs, so a mask is only
    // per-lane when every reader tests this lane's bit. A scalar consumer — a mask count
    // (S_BCNT1/S_FF1), a save/restore of the mask (S_AND/OR with EXEC), a phi carrying a mask —
    // would see a different set of lanes per subgroup; those keep Wave64.
    Ir::UseIndex mask_uses;
    bool mask_uses_built = false;
    const auto mask_is_local = [&](u32 id) {
        if (id == Ir::NoValue || id >= program.values.size()) {
            return false;
        }
        if (!mask_uses_built) {
            mask_uses = Ir::BuildUses(program);
            mask_uses_built = true;
        }
        std::vector<u8> visited(program.values.size(), 0);
        std::vector<u32> worklist;
        visited[id] = 1;
        worklist.push_back(id);
        while (!worklist.empty()) {
            const u32 cur = worklist.back();
            worklist.pop_back();
            for (const Ir::Use& use : mask_uses.UsesOf(cur)) {
                if (use.kind != Ir::UseKind::Inst || use.block >= program.blocks.size() ||
                    use.index >= program.blocks[use.block].insts.size()) {
                    return false;
                }
                const Ir::Inst& user = program.blocks[use.block].insts[use.index];
                switch (user.op) {
                case Ir::Op::LaneSelect:
                case Ir::Op::LaneMask:
                case Ir::Op::LaneRegionBegin:
                case Ir::Op::LaneRegionEnd:
                    break;
                case Ir::Op::And:
                case Ir::Op::Or:
                case Ir::Op::Xor:
                case Ir::Op::Not:
                case Ir::Op::Copy:
                case Ir::Op::QuadMask:
                case Ir::Op::Select: {
                    if (user.op == Ir::Op::Select && use.arg == 0) {
                        return false;
                    }
                    if (user.result == Ir::NoValue || user.result >= program.values.size()) {
                        return false;
                    }
                    if (!visited[user.result]) {
                        visited[user.result] = 1;
                        worklist.push_back(user.result);
                    }
                    break;
                }
                case Ir::Op::Lo32:
                case Ir::Op::Hi32: {
                    if (user.result == Ir::NoValue || user.result >= program.values.size()) {
                        return false;
                    }
                    const bool want_lo = user.op == Ir::Op::Lo32;
                    for (const Ir::Use& hu : mask_uses.UsesOf(user.result)) {
                        if (hu.kind != Ir::UseKind::Inst || hu.block >= program.blocks.size() ||
                            hu.index >= program.blocks[hu.block].insts.size()) {
                            return false;
                        }
                        const Ir::Inst& m = program.blocks[hu.block].insts[hu.index];
                        const auto m_args = program.Args(m);
                        if (m.op != Ir::Op::Make64 || m_args.size() != 2 ||
                            hu.arg != (want_lo ? 0u : 1u) || m.result == Ir::NoValue ||
                            m.result >= program.values.size()) {
                            return false;
                        }
                        const u32 other_id = m_args[want_lo ? 1u : 0u];
                        if (other_id >= program.values.size()) {
                            return false;
                        }
                        const Ir::ValueInfo& ov = program.values[other_id];
                        if (ov.kind != Ir::ValueKind::Inst || ov.block >= program.blocks.size() ||
                            ov.index >= program.blocks[ov.block].insts.size()) {
                            return false;
                        }
                        const Ir::Inst& other = program.blocks[ov.block].insts[ov.index];
                        const auto o_args = program.Args(other);
                        if (other.op != (want_lo ? Ir::Op::Hi32 : Ir::Op::Lo32) ||
                            o_args.size() != 1 || o_args[0] != cur) {
                            return false;
                        }
                        if (!visited[m.result]) {
                            visited[m.result] = 1;
                            worklist.push_back(m.result);
                        }
                    }
                    break;
                }
                case Ir::Op::ICmp:
                    // Dead SCC nonzero check emitted by S_AND/OR/NOR/XOR/NOT_B64 when SCC is unused.
                    if (user.result == Ir::NoValue || mask_uses.HasUses(user.result)) {
                        return false;
                    }
                    break;
                default:
                    if (!Ir::IsMemoryOp(user.op) || user.imm >= program.mem.size()) {
                        return false;
                    }
                    if (program.mem[user.imm].exec_arg == Ir::NoArg ||
                        use.arg != program.mem[user.imm].exec_arg) {
                        return false;
                    }
                    break;
                }
            }
        }
        return true;
    };

    // Any non-entry definition of EXEC (comparison masks, saved EXEC masks, or 64-bit scalar
    // operations writing EXEC) makes the shader wave-mask aware. Note that every PS4 OrbShdr
    // starts with `s_mov_b32 vcc_hi, <imm>` (0xBEEB03FF) to name its header length, so a bare
    // scalar write to VCC is not itself a wave op; any wave-mask producer or consumer of VCC
    // goes through Op::Ballot, Op::LaneSelect, Op::LaneMask, or BranchCond::Vccz/Vccnz below.
    // Likewise, EmitExportInst attaches the entry EXEC value to every `EXP ... vm` node even in
    // a uniform block (where EmitExport ignores exec_arg), so an unmodified entry EXEC referenced
    // only by uniform exports is not a wave64 dependency.
    if (!local) {
        for (u32 id = 0; id < program.values.size(); ++id) {
            const Ir::ValueInfo& value = program.values[id];
            if (value.var == Ir::NoVar) {
                continue;
            }
            const Ir::VarKind kind = Ir::VariableOf(value.var).kind;
            if (kind == Ir::VarKind::Exec && value.kind != Ir::ValueKind::Entry) {
                return true;
            }
        }
    } else {
        for (u32 id = 0; id < program.values.size(); ++id) {
            const Ir::ValueInfo& value = program.values[id];
            if (value.var == Ir::NoVar) {
                continue;
            }
            const Ir::VarKind kind = Ir::VariableOf(value.var).kind;
            if (kind == Ir::VarKind::Exec && value.kind != Ir::ValueKind::Entry &&
                !mask_is_local(id)) {
                return true;
            }
        }
    }

    for (const Ir::Block& block : program.blocks) {
        if (block.divergent && !local) {
            return true;
        }
        for (const Ir::Phi& phi : block.phis) {
            if (phi.var != Ir::NoVar) {
                const Ir::VarKind kind = Ir::VariableOf(phi.var).kind;
                if (kind == Ir::VarKind::Exec) {
                    return true;
                }
            }
        }
        switch (block.cond) {
        case Cfg::BranchCond::Vccz:
        case Cfg::BranchCond::Vccnz:
        case Cfg::BranchCond::Execz:
        case Cfg::BranchCond::Execnz:
            // The guest scalar branch is wave-wide; each 32-lane subgroup would test its own
            // half of the mask and could take the other arm.
            return true;
        case Cfg::BranchCond::Indirect:
            return true;
        default:
            break;
        }
        for (const Ir::Inst& inst : block.insts) {
            switch (inst.op) {
            case Ir::Op::Ballot:
                // The compare's mask reaches LaneSelect/LaneMask as a per-lane predicate; any
                // other reader is wave-wide (see mask_is_local).
                if (!local || !mask_is_local(inst.result)) {
                    return true;
                }
                break;
            case Ir::Op::LaneSelect:
            case Ir::Op::LaneMask:
            case Ir::Op::LaneRegionBegin:
            case Ir::Op::LaneRegionEnd:
                // Mask construction and per-lane selection: every consumer tests this lane's
                // bit, so the subgroup's own 32 lanes are the whole truth.
                if (!local) {
                    return true;
                }
                break;
            case Ir::Op::QuadMask:
                // A quad (4 adjacent lanes) never crosses a 32-lane wave boundary, so QuadMask
                // is bit-identical per lane in Wave32 when its result is only consumed locally.
                if (!local || !mask_is_local(inst.result)) {
                    return true;
                }
                break;
            case Ir::Op::ReadLane:
            case Ir::Op::ReadFirstLane:
            case Ir::Op::WriteLane:
            case Ir::Op::Mbcnt:
            case Ir::Op::DataAppend:
            case Ir::Op::DataConsume:
            case Ir::Op::Opaque:
                return true;
            case Ir::Op::Barrier:
                if (stage == Spirv::Stage::Compute) {
                    return true;
                }
                break;
            default:
                break;
            }
            const bool is_mem = Ir::IsMemoryOp(inst.op);
            if (is_mem && inst.imm >= program.mem.size()) {
                return true;
            }
            const Ir::MemInfo* mem = is_mem ? &program.mem[inst.imm] : nullptr;
            const auto args = program.Args(inst);
            for (u32 arg_idx = 0; arg_idx < args.size(); ++arg_idx) {
                const u32 arg_id = args[arg_idx];
                if (arg_id >= program.values.size()) {
                    continue;
                }
                const Ir::ValueInfo& arg_val = program.values[arg_id];
                if (arg_val.var == Ir::NoVar) {
                    continue;
                }
                const Ir::VarKind arg_kind = Ir::VariableOf(arg_val.var).kind;
                if (arg_kind == Ir::VarKind::Exec) {
                    const bool uniform_export_vm =
                        mem != nullptr && mem->kind == Ir::MemKind::Export &&
                        !block.divergent && arg_idx == mem->exec_arg &&
                        arg_val.kind == Ir::ValueKind::Entry;
                    // BB_V2_AUTO_WAVE32_LOCAL: an EXEC operand is per-lane when it is the
                    // instruction's memory guard or the mask a lane pseudo-op tests. A scalar
                    // operation that reads the mask itself (S_BCNT1/S_FF1 and the like) still
                    // counts the guest's 64 lanes, so it keeps Wave64.
                    const bool lane_mask_op =
                        inst.op == Ir::Op::Ballot || inst.op == Ir::Op::LaneSelect ||
                        inst.op == Ir::Op::LaneMask || inst.op == Ir::Op::LaneRegionBegin ||
                        inst.op == Ir::Op::LaneRegionEnd ||
                        ((inst.op == Ir::Op::QuadMask || inst.op == Ir::Op::And ||
                          inst.op == Ir::Op::Or || inst.op == Ir::Op::Xor ||
                          inst.op == Ir::Op::Not || inst.op == Ir::Op::Copy ||
                          (inst.op == Ir::Op::Select && arg_idx != 0)) &&
                         mask_is_local(inst.result));
                    if (!uniform_export_vm && !(local && (is_mem || lane_mask_op))) {
                        return true;
                    }
                }
            }
            if (mem != nullptr) {
                if (mem->exec_arg != Ir::NoArg &&
                    (mem->kind != Ir::MemKind::Export || block.divergent) && !local) {
                    return true;
                }
                switch (mem->kind) {
                case Ir::MemKind::Swizzle:
                case Ir::MemKind::DataAppend:
                case Ir::MemKind::DataConsume:
                case Ir::MemKind::Clock:
                    return true;
                case Ir::MemKind::SharedLoad:
                case Ir::MemKind::SharedStore:
                case Ir::MemKind::SharedAtomic:
                    if (!tess_lds) {
                        return true;
                    }
                    break;
                default:
                    break;
                }
            }
        }
    }

    if (stage == Spirv::Stage::Fragment && bb_env_on("BB_V2_AUTO_WAVE32_SELECTIVE") != 0) {
        bool has_lifted_branch = false;
        for (const Ir::Block& block : program.blocks) {
            if (block.cond == Cfg::BranchCond::LaneTrue ||
                block.cond == Cfg::BranchCond::LaneFalse) {
                has_lifted_branch = true;
                break;
            }
        }
        if (!has_lifted_branch && plan.export_nodes < 4 && program.machine_instructions < 256) {
            std::array<u64, 4> vgpr_mask{};
            u32 distinct_vgprs = 0;
            for (const Ir::ValueInfo& val : program.values) {
                if (val.var == Ir::NoVar) {
                    continue;
                }
                const Ir::VarRef ref = Ir::VariableOf(val.var);
                if (ref.kind == Ir::VarKind::Vgpr && ref.index < 256) {
                    const u64 bit = u64{1} << (ref.index & 63u);
                    u64& word = vgpr_mask[ref.index >> 6];
                    if ((word & bit) == 0) {
                        word |= bit;
                        ++distinct_vgprs;
                    }
                }
            }
            if (distinct_vgprs < 24) {
                return true;
            }
        }
    }

    return false;
}

} // namespace GcnV2::Plan
