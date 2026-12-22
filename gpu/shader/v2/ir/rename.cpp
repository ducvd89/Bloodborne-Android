// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: SSA renaming. Values live in per-variable stacks; walking the
// dominator tree pushes definitions and restores the stack at block exit, and every edge
// records the current value into the successor's phi.
#include "shader/v2/ir/emitter.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <span>
#include <string>

#include <fmt/format.h>
#include <string_view>

#include "games/game_profile.h"
#include "shader/v2/cfg/exec_lift.h"
#include "shim/bb_env.h"

namespace GcnV2::Ir {

u64 Emitter::EntryBits(u32 var) const {
    switch (VariableOf(var).kind) {
    case VarKind::Exec:
        return ~u64{0};
    case VarKind::Vcc:
    case VarKind::Scc:
    case VarKind::M0:
        return 0;
    default:
        return 0;
    }
}

u32 Emitter::ValueOfVar(u32 var) {
    auto& stack = stacks[var];
    if (!stack.empty()) {
        return stack.back();
    }
    if (entry_values[var] == NoValue) {
        entry_values[var] = program.AddValue(VariableType(var), VariableUniform(var),
                                             ValueKind::Entry, var, EntryBits(var));
    }
    stack.push_back(entry_values[var]);
    return entry_values[var];
}

void Emitter::DefineVar(u32 var, u32 value) {
    if (var == NoVar || var >= VarCount) {
        return;
    }
    program.Value(value).var = var;
    if (lane_region_open &&
        std::ranges::none_of(deferred_vars, [var](const auto& entry) { return entry.first == var; })) {
        deferred_vars.emplace_back(var, ValueOfVar(var));
    }
    auto& stack = stacks[var];
    changes.emplace_back(var, u32(stack.size()));
    stack.push_back(value);
}

namespace {

/// BB_V2_DEFER_LANE_SELECT, else the game profile (Game::V2DeferLaneSelect): see
/// Emitter::defer_lane_select.
bool DeferLaneSelectEnabled() {
    return Game::V2DeferLaneSelect();
}

/// A decoded destination slot. The decoders keep a VOPC or VOP2 carry result in dst[1] while
/// dst_count counts only the instruction's named destinations (the VCC is implicit in the
/// encoding), so callers that ask what an instruction writes must look at every valid slot.
bool IsDecodedDst(const GcnV2::InstOperand& dst) {
    return dst.field != OperandField::Undefined && dst.type != GcnV2::ScalarType::Undefined;
}

/// A divergent block whose inactive lanes never show their VGPRs to another lane and whose EXEC
/// stays: no instruction writes EXEC, none reads another lane's register (readlane, writelane,
/// swizzle, permute; GCN 1.1 has no DPP).
bool WritesExec(const GcnV2::Inst& inst) {
    // Implicit EXEC writers: V_CMPX/V_CMPSX (EXEC &= compare), the *_SAVEEXEC forms and the
    // GCN fork/join branches; their EXEC is not among the decoded destinations.
    const std::string_view name = inst.name ? inst.name : "";
    if (name.starts_with("V_CMPX") || name.starts_with("V_CMPSX") ||
        name.find("SAVEEXEC") != std::string_view::npos || name.starts_with("S_CBRANCH_JOIN") ||
        name.find("_FORK") != std::string_view::npos) {
        return true;
    }
    for (const GcnV2::InstOperand& dst : inst.dst) {
        if (!IsDecodedDst(dst)) {
            continue;
        }
        if (dst.field == OperandField::ExecLo || dst.field == OperandField::ExecHi) {
            return true;
        }
    }
    return false;
}

/// A block a back edge returns to. The SPIR-V loop merge instruction must stay in that block,
/// and a lane region moves the block's terminator (with its OpLoopMerge or OpSelectionMerge)
/// into the region's merge block, so a region must not open there before the emitter learns to
/// split the header (spirv_control.cpp does that for an If node, not for a region).
bool BlockIsLoopHeader(const Cfg::Program& cfg, const Cfg::Dominators& dominators, u32 block) {
    if (block >= cfg.blocks.size()) {
        return false;
    }
    for (const u32 pred : cfg.blocks[block].pred) {
        if (pred < dominators.reachable.size() && dominators.reachable[pred] != 0 &&
            dominators.Dominates(block, pred)) {
            return true;
        }
    }
    return false;
}

/// BB_V2_LANE_REGIONS (with BB_V2_DEFER_LANE_SELECT): a stretch's safe instructions run inside a
/// structured if on the lane's EXEC bit instead of selecting every written register.
bool LaneRegionsEnabled() {
    return Game::V2LaneRegions(); // the variable, else the game profile
}

/// Whether `inst` may run inside a lane region: it writes vector registers only (a uniform value
/// written there would be missing in the other lanes), reads no other lane, needs no implicit
/// derivatives (sampling in non-uniform control flow) and exports nothing. Scalar instructions
/// without destinations (waits, nops) do not end a region.
///
/// The destination check looks at every decoded slot, not dst_count: a VOP2 V_ADD_I32/V_SUB_I32
/// (and the other VOP3B forms in their VOP2 encoding) writes the carry into VCC implicitly, and
/// the translator reproduces that carry with a subgroup ballot. A ballot inside the region's
/// per-lane branch is executed in non-uniform control flow (undefined in Vulkan); inFAMOUS builds
/// loop masks from such a carry and hung with the regions (2026-11-14), so the instruction has to
/// stay on the select path. DS_APPEND/DS_CONSUME are the same through their GDS ballot.
bool SafeInRegion(const GcnV2::Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    if (name.starts_with("S_")) {
        return inst.dst_count == 0 &&
               (name.starts_with("S_WAITCNT") || name.starts_with("S_NOP") ||
                name.starts_with("S_SETPRIO") || name.starts_with("S_SLEEP"));
    }
    for (const GcnV2::InstOperand& dst : inst.dst) {
        if (IsDecodedDst(dst) && dst.field != OperandField::VectorGPR) {
            return false;
        }
    }
    if (name.find("LANE") != std::string_view::npos || name.find("SWIZZLE") != std::string_view::npos ||
        name.find("PERMUTE") != std::string_view::npos || name.starts_with("EXP") ||
        name.starts_with("V_CMP") || name.starts_with("IMAGE_GET_LOD") ||
        name.starts_with("DS_APPEND") || name.starts_with("DS_CONSUME")) {
        return false;
    }
    if (name.starts_with("IMAGE_SAMPLE") || name.starts_with("IMAGE_GATHER")) {
        // Explicit LOD (_L, _LZ) or derivatives (_D) only.
        for (size_t at = 0; at < name.size();) {
            const size_t end = std::min(name.find('_', at), name.size());
            const std::string_view token = name.substr(at, end - at);
            if (token == "L" || token == "LZ" || token == "D") {
                return true;
            }
            at = end + 1;
        }
        return false;
    }
    return true;
}

/// 0: deferrable (an EXEC write only ends a stretch, see RenameBlock); 1: writes EXEC (counted
/// for the statistics only); 2: reads another lane. `name` gets the mnemonic.
u32 DeferrableBlock(std::span<const GcnV2::Inst> insts, u32 begin, u32 end, const char*& name_out) {
    u32 result = 0;
    for (u32 i = begin; i <= end && i < insts.size(); ++i) {
        const GcnV2::Inst& inst = insts[i];
        if (WritesExec(inst) && result == 0) {
            name_out = inst.name;
            result = 1;
        }
        const std::string_view name = inst.name ? inst.name : "";
        if (name.find("lane") != std::string_view::npos ||
            name.find("swizzle") != std::string_view::npos ||
            name.find("permute") != std::string_view::npos) {
            name_out = inst.name;
            return 2;
        }
    }
    return result;
}

} // namespace

bool Emitter::DeferLaneSelect(u32 var, u32 entry_value) {
    if (!defer_lane_select) {
        return false;
    }
    if (deferred_exec == NoValue) {
        deferred_exec = Exec();
    }
    if (std::ranges::none_of(deferred_vars, [var](const auto& entry) { return entry.first == var; })) {
        deferred_vars.emplace_back(var, entry_value);
    }
    return true;
}

void Emitter::RenameBlock(u32 cfg_block) {
    if (cfg_block >= program.block_of_cfg.size()) {
        return;
    }
    const u32 ir_index = program.block_of_cfg[cfg_block];
    if (ir_index == NoBlock) {
        return;
    }
    const size_t change_mark = changes.size();
    block = &program.blocks[ir_index];
    block_index = ir_index;
    Block& ir_block = *block;

    for (Phi& phi : ir_block.phis) {
        DefineVar(phi.var, phi.result);
    }

    const Cfg::Block& machine_block = cfg.blocks[cfg_block];
    const char* refuser = nullptr;
    const u32 refusal = ir_block.divergent ? DeferrableBlock(insts, machine_block.begin_index,
                                                             machine_block.end_index, refuser)
                                           : 0;
    defer_lane_select = DeferLaneSelectEnabled() && ir_block.divergent && refusal != 2;
    // BB_V2_DEFER_STATS=1 (diagnostics): divergent blocks and why they were not deferrable.
    static const bool defer_stats = bb_env_on("BB_V2_DEFER_STATS") != 0;
    if (defer_stats && ir_block.divergent) {
        static std::atomic<u64> counts[3]{};
        static std::atomic<u64> total{0};
        counts[refusal].fetch_add(1, std::memory_order_relaxed);
        static std::mutex names_mutex;
        static std::map<std::string, u64> names;
        if (refuser != nullptr) {
            std::scoped_lock lock{names_mutex};
            ++names[refuser];
        }
        if (total.fetch_add(1) % 2000 == 1999) {
            std::scoped_lock lock{names_mutex};
            std::string top;
            for (const auto& [n, c] : names) {
                top += fmt::format(" {}:{}", n, c);
            }
            std::printf("V2 defer: divergent blocks %llu deferrable, %llu write EXEC, %llu cross-lane;%s\n",
                        (unsigned long long)counts[0].load(), (unsigned long long)counts[1].load(),
                        (unsigned long long)counts[2].load(), top.c_str());
        }
    }
    deferred_exec = NoValue;
    deferred_vars.clear();
    // The inactive lanes get their values from the stretch's start back: one select per written
    // register, at the block's end and before each EXEC write (the next stretch has its own mask).
    // With BB_V2_LANE_REGIONS the selects right after a region's end are its merges (OpPhi).
    lane_region_open = false;
    bool& region_open = lane_region_open;
    const auto flush_deferred = [&] {
        const bool merge = region_open;
        // A merge's OpPhi operands must already have one type before the branch: convert the
        // region's current value to the entry value's type here, inside the region body (a
        // conversion emitted in the merge block would neither dominate the incoming edge nor
        // precede the Phis). The type is the entry value's, which the other predecessors of the
        // merge share.
        std::vector<u32> merge_values;
        if (region_open) {
            merge_values.reserve(deferred_vars.size());
            for (const auto& [var, entry_value] : deferred_vars) {
                merge_values.push_back(
                    EnsureType(ValueOfVar(var), program.Value(entry_value).type));
            }
            program.AddVoid(*block, Op::LaneRegionEnd, {}, 0, 0, current_pc);
            region_open = false;
        }
        size_t merge_index = 0;
        for (const auto& [var, entry_value] : deferred_vars) {
            const u32 value = merge ? merge_values[merge_index++] : ValueOfVar(var);
            const Type type =
                merge ? program.Value(entry_value).type : program.Value(value).type;
            DefineVar(var, Emit(Op::LaneSelect, type, false, {deferred_exec, value, entry_value},
                                0, merge ? u32(FlagRegionMerge) : 0u));
        }
        deferred_vars.clear();
        deferred_exec = NoValue;
    };
    // A loop header keeps the block's merge instruction (OpLoopMerge) after its instructions;
    // moving the terminator into a region's merge block would leave the back edge without a
    // loop header (spirv-val: "back-edges can only be formed between a block and a loop
    // header"). Lifted loop headers split the OpLoopMerge into a pre-body label in
    // spirv_control.cpp so lane regions are safe there; unlifted headers keep deferred selects.
    const bool lifted_loop =
        exec_lifts != nullptr && cfg_block < exec_lifts->lifted_loop_header.size() &&
        exec_lifts->lifted_loop_header[cfg_block] != 0;
    const bool regions = defer_lane_select && LaneRegionsEnabled() &&
                         (!BlockIsLoopHeader(cfg, dominators, cfg_block) || lifted_loop);
    for (u32 i = machine_block.begin_index; i <= machine_block.end_index && i < insts.size();
         ++i) {
        current_pc = i < cfg.index_to_pc.size() ? cfg.index_to_pc[i] : 0;
        if (exec_lifts != nullptr) {
            if (cfg_block < exec_lifts->block_branch_inst.size() &&
                exec_lifts->block_branch_inst[cfg_block] == i) {
                if (defer_lane_select) {
                    flush_deferred();
                }
                const std::string_view bname = insts[i].name ? insts[i].name : "";
                if (bname.starts_with("V_CMPX") || bname.starts_with("V_CMPSX")) {
                    TranslateVopc(insts[i], false, &ir_block.branch_cond);
                } else {
                    u32 mask_src = 0;
                    if (bname == "S_ANDN2_B64") {
                        mask_src = 1;
                    } else if (bname == "S_AND_B64" && insts[i].src_count >= 2 &&
                               insts[i].src[0].field == OperandField::ExecLo) {
                        mask_src = 1;
                    }
                    const u32 mask = ReadSrc(insts[i], mask_src, Type::B64);
                    ir_block.branch_cond = Emit(Op::LaneMask, Type::U1, false, {mask});
                }
                continue;
            }
            if (i < exec_lifts->skip_inst.size() && exec_lifts->skip_inst[i] != 0) {
                continue;
            }
            if (i < exec_lifts->demote_inst.size() && exec_lifts->demote_inst[i] != 0) {
                TranslateDemote(insts[i]);
                continue;
            }
        }
        if (defer_lane_select && WritesExec(insts[i])) {
            flush_deferred();
        } else if (regions) {
            const bool safe = SafeInRegion(insts[i]);
            if (region_open && !safe) {
                flush_deferred(); // the region ends before an instruction that must see every lane
            } else if (!region_open && safe && insts[i].name != nullptr &&
                       !std::string_view(insts[i].name).starts_with("S_")) {
                if (deferred_exec == NoValue) {
                    deferred_exec = Exec();
                }
                program.AddVoid(*block, Op::LaneRegionBegin, {deferred_exec}, 0, 0, current_pc);
                region_open = true;
            }
        }
        TranslateInstruction(insts[i]);
    }
    if (defer_lane_select) {
        flush_deferred();
        defer_lane_select = false;
    }

    // The phi of a successor takes this block's current value for the variable.
    for (const Cfg::Edge& edge : machine_block.succ) {
        if (edge.target == Cfg::NoBlock || edge.target >= program.block_of_cfg.size()) {
            continue;
        }
        const u32 target = program.block_of_cfg[edge.target];
        if (target == NoBlock) {
            continue;
        }
        for (Phi& phi : program.blocks[target].phis) {
            program.MutableIncoming(phi)[cfg_block] = EnsureType(ValueOfVar(phi.var), phi.type);
        }
    }

    for (const u32 child : dom_children[cfg_block]) {
        RenameBlock(child);
    }

    while (changes.size() > change_mark) {
        const auto [var, previous_size] = changes.back();
        changes.pop_back();
        stacks[var].resize(previous_size);
    }
    block = nullptr;
}

void Emitter::FinishPhis() {
    for (Block& ir_block : program.blocks) {
        for (Phi& phi : ir_block.phis) {
            for (u32& incoming : program.MutableIncoming(phi)) {
                if (incoming == NoValue) {
                    incoming = program.Undef(phi.type, phi.uniform);
                }
            }
        }
    }
}

void Emitter::Run() {
    dom_children.assign(cfg.blocks.size(), {});
    for (u32 b = 0; b < cfg.blocks.size(); ++b) {
        if (!cfg.IsReachable(b) || b == cfg.entry) {
            continue;
        }
        const u32 parent = dominators.idom[b];
        if (parent < dom_children.size() && parent != b) {
            dom_children[parent].push_back(b);
        }
    }
    if (cfg.entry < cfg.blocks.size()) {
        RenameBlock(cfg.entry);
    }
    FinishPhis();
}

} // namespace GcnV2::Ir
