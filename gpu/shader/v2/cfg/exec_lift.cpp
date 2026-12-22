// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/cfg/exec_lift.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <unordered_set>

#include "shader/v2/cfg/exec.h"
#include "shader/v2/ir/defs.h"

namespace GcnV2::Cfg {

namespace {

constexpr u32 kSgprCount = 104;
constexpr u32 kVccBit = 104;
constexpr u32 kSccBit = 105;
constexpr u32 kM0Bit = 106;
constexpr u32 kNumScalarBits = 107;

struct RegMask {
    std::array<u64, 2> words{};

    void Set(u32 bit) {
        if (bit < kNumScalarBits) {
            words[bit >> 6] |= u64{1} << (bit & 63u);
        }
    }
    [[nodiscard]] bool Test(u32 bit) const {
        return bit < kNumScalarBits && ((words[bit >> 6] >> (bit & 63u)) & 1u) != 0;
    }
    void Clear(u32 bit) {
        if (bit < kNumScalarBits) {
            words[bit >> 6] &= ~(u64{1} << (bit & 63u));
        }
    }
    void Or(const RegMask& other) {
        words[0] |= other.words[0];
        words[1] |= other.words[1];
    }
    [[nodiscard]] bool Overlaps(const RegMask& other) const {
        return ((words[0] & other.words[0]) | (words[1] & other.words[1])) != 0;
    }
    [[nodiscard]] bool Any() const {
        return (words[0] | words[1]) != 0;
    }
};

bool IsDecodedDst(const InstOperand& dst) {
    return dst.field != OperandField::Undefined && dst.type != ScalarType::Undefined;
}

bool Is64BitType(ScalarType type) {
    return type == ScalarType::Uint64 || type == ScalarType::Sint64 ||
           type == ScalarType::Float64;
}

bool IsCmpx(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    return name.starts_with("V_CMPX") || name.starts_with("V_CMPSX");
}

bool IsSaveExec(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    return name.find("SAVEEXEC_B64") != std::string_view::npos;
}

bool WritesExec(const Inst& inst) {
    if (IsCmpx(inst) || IsSaveExec(inst)) {
        return true;
    }
    for (const InstOperand& dst : inst.dst) {
        if (IsDecodedDst(dst) &&
            (dst.field == OperandField::ExecLo || dst.field == OperandField::ExecHi)) {
            return true;
        }
    }
    return false;
}

bool ReadsRawExec(const Inst& inst) {
    for (u32 i = 0; i < inst.src_count; ++i) {
        if (inst.src[i].field == OperandField::ExecLo ||
            inst.src[i].field == OperandField::ExecHi) {
            return true;
        }
    }
    return false;
}

bool IsNopOrWait(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    return name.starts_with("S_NOP") || name.starts_with("S_WAITCNT");
}

bool IsForbiddenCrossLane(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    if (name.find("READLANE") != std::string_view::npos ||
        name.find("READFIRSTLANE") != std::string_view::npos ||
        name.find("WRITELANE") != std::string_view::npos ||
        name.find("SWIZZLE") != std::string_view::npos ||
        name.find("PERMUTE") != std::string_view::npos ||
        name.starts_with("V_MBCNT") || name.starts_with("DS_APPEND") ||
        name.starts_with("DS_CONSUME") || name.starts_with("S_BARRIER") ||
        name.starts_with("S_SENDMSG")) {
        return true;
    }
    // VOP2/VOP3B integer add/sub with carry-out lower VCC carry via Op::Ballot.
    if (name.starts_with("V_ADD_I32") || name.starts_with("V_SUB_I32") ||
        name.starts_with("V_SUBREV_I32") || name.starts_with("V_ADDC_U32") ||
        name.starts_with("V_SUBB_U32") || name.starts_with("V_SUBBREV_U32")) {
        return true;
    }
    return false;
}

bool IsWqm(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    return name.starts_with("S_WQM");
}

bool IsImplicitLodSample(const Inst& inst) {
    const std::string_view name = inst.name ? inst.name : "";
    if (name.starts_with("IMAGE_GET_LOD")) {
        return true;
    }
    if (!name.starts_with("IMAGE_SAMPLE") && !name.starts_with("IMAGE_GATHER")) {
        return false;
    }
    for (size_t at = 0; at < name.size();) {
        const size_t end = std::min(name.find('_', at), name.size());
        const std::string_view token = name.substr(at, end - at);
        if (token == "L" || token == "LZ" || token == "D") {
            return false;
        }
        at = end + 1;
    }
    return true;
}

bool IsMemoryOrResourceOp(const Inst& inst) {
    return inst.encoding == Encoding::SMRD || inst.encoding == Encoding::MUBUF ||
           inst.encoding == Encoding::MTBUF || inst.encoding == Encoding::MIMG ||
           inst.encoding == Encoding::DS;
}

void AddOperandUse(const Inst& inst, const InstOperand& op, RegMask& uses) {
    switch (op.field) {
    case OperandField::ScalarGPR: {
        if (IsMemoryOrResourceOp(inst)) {
            // Resource descriptors (T#/V#/S#) span up to 8 SGPRs; mark conservatively.
            const u32 end = std::min(op.code + 8u, kSgprCount);
            for (u32 r = op.code; r < end; ++r) {
                uses.Set(r);
            }
        } else {
            uses.Set(op.code);
            if (Is64BitType(op.type) && op.code + 1 < kSgprCount) {
                uses.Set(op.code + 1);
            }
        }
        break;
    }
    case OperandField::VccLo:
    case OperandField::VccHi:
        uses.Set(kVccBit);
        break;
    case OperandField::Scc:
        uses.Set(kSccBit);
        break;
    case OperandField::M0:
        uses.Set(kM0Bit);
        break;
    default:
        break;
    }
}

void AddOperandDef(const Inst& inst, const InstOperand& dst, RegMask& defs) {
    switch (dst.field) {
    case OperandField::ScalarGPR: {
        if (Ir::MemoryHasDestination(inst)) {
            const u32 words = Ir::MemoryWordCount(inst);
            const u32 end = std::min(dst.code + words, kSgprCount);
            for (u32 r = dst.code; r < end; ++r) {
                defs.Set(r);
            }
        } else {
            defs.Set(dst.code);
            if (Is64BitType(dst.type) && dst.code + 1 < kSgprCount) {
                defs.Set(dst.code + 1);
            }
        }
        break;
    }
    case OperandField::VccLo:
    case OperandField::VccHi:
        defs.Set(kVccBit);
        break;
    case OperandField::Scc:
        defs.Set(kSccBit);
        break;
    case OperandField::M0:
        defs.Set(kM0Bit);
        break;
    default:
        break;
    }
}

void InstScalarDefUse(const Inst& inst, RegMask& defs, RegMask& uses) {
    defs = {};
    uses = {};
    for (u32 i = 0; i < inst.src_count; ++i) {
        AddOperandUse(inst, inst.src[i], uses);
    }
    for (const InstOperand& dst : inst.dst) {
        if (IsDecodedDst(dst)) {
            AddOperandDef(inst, dst, defs);
        }
    }
    const std::string_view name = inst.name ? inst.name : "";
    if (name == "S_CBRANCH_SCC0" || name == "S_CBRANCH_SCC1" ||
        name.starts_with("S_ADDC_") || name.starts_with("S_SUBB_") ||
        name.starts_with("S_CSELECT_")) {
        uses.Set(kSccBit);
    }
    if (name == "S_CBRANCH_VCCZ" || name == "S_CBRANCH_VCCNZ" ||
        name.starts_with("V_ADDC_") || name.starts_with("V_SUBB_") ||
        name.starts_with("V_SUBBREV_") || name.starts_with("V_CNDMASK_")) {
        uses.Set(kVccBit);
    }
    if (inst.encoding == Encoding::DS) {
        uses.Set(kM0Bit);
    }
    if (Ir::WritesScc(inst) || IsSaveExec(inst)) {
        defs.Set(kSccBit);
    }
}

struct Liveness {
    std::vector<RegMask> live_in;
    std::vector<RegMask> live_out;
    std::vector<RegMask> block_def;
};

Liveness ComputeScalarLiveness(std::span<const Inst> insts, const Program& cfg) {
    const u32 n = u32(cfg.blocks.size());
    Liveness liveness;
    liveness.live_in.resize(n);
    liveness.live_out.resize(n);
    liveness.block_def.resize(n);
    std::vector<RegMask> block_use(n);

    for (u32 b = 0; b < n; ++b) {
        if (!cfg.IsReachable(b)) {
            continue;
        }
        const Block& block = cfg.blocks[b];
        RegMask defs_so_far{};
        for (u32 i = block.begin_index; i <= block.end_index && i < insts.size(); ++i) {
            RegMask d, u;
            InstScalarDefUse(insts[i], d, u);
            for (u32 w = 0; w < 2; ++w) {
                block_use[b].words[w] |= u.words[w] & ~defs_so_far.words[w];
            }
            defs_so_far.Or(d);
        }
        liveness.block_def[b] = defs_so_far;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (u32 b = n; b-- > 0;) {
            if (!cfg.IsReachable(b)) {
                continue;
            }
            RegMask out{};
            for (const Edge& edge : cfg.blocks[b].succ) {
                if (edge.target < n && cfg.IsReachable(edge.target)) {
                    out.Or(liveness.live_in[edge.target]);
                }
            }
            RegMask in = block_use[b];
            for (u32 w = 0; w < 2; ++w) {
                in.words[w] |= out.words[w] & ~liveness.block_def[b].words[w];
            }
            if (out.words != liveness.live_out[b].words ||
                in.words != liveness.live_in[b].words) {
                liveness.live_out[b] = out;
                liveness.live_in[b] = in;
                changed = true;
            }
        }
    }
    return liveness;
}

bool IsEmptyArm(const Node& node) {
    switch (node.kind) {
    case NodeKind::Block:
    case NodeKind::If:
    case NodeKind::Loop:
    case NodeKind::StateMachine:
        return false;
    case NodeKind::Sequence:
        for (const Node& child : node.children) {
            if (!IsEmptyArm(child)) {
                return false;
            }
        }
        return true;
    case NodeKind::Break:
    case NodeKind::Continue:
    case NodeKind::Exit:
        return true;
    }
    return false;
}

void CollectNodeBlocks(const Node& node, std::vector<u32>& out) {
    switch (node.kind) {
    case NodeKind::Block:
        if (node.block != NoBlock) {
            out.push_back(node.block);
        }
        break;
    case NodeKind::If:
        if (node.block != NoBlock) {
            out.push_back(node.block);
        }
        for (const Node& child : node.children) {
            CollectNodeBlocks(child, out);
        }
        break;
    case NodeKind::Sequence:
    case NodeKind::Loop:
        for (const Node& child : node.children) {
            CollectNodeBlocks(child, out);
        }
        break;
    case NodeKind::StateMachine:
        for (const StateCase& c : node.cases) {
            if (c.block != NoBlock) {
                out.push_back(c.block);
            }
        }
        break;
    case NodeKind::Break:
    case NodeKind::Continue:
    case NodeKind::Exit:
        break;
    }
}

bool IsSgprPair(const InstOperand& op, u32 base) {
    return op.field == OperandField::ScalarGPR && op.code == base;
}

bool IsExecDst(const Inst& inst) {
    return inst.dst_count != 0 && inst.dst[0].field == OperandField::ExecLo;
}

bool IsExecSrc(const InstOperand& op) {
    return op.field == OperandField::ExecLo;
}

bool IsRestoreExecPair(const Inst& inst, u32 s_save) {
    const std::string_view name = inst.name ? inst.name : "";
    if (!IsExecDst(inst)) {
        return false;
    }
    if (name == "S_MOV_B64" && inst.src_count >= 1) {
        return IsSgprPair(inst.src[0], s_save);
    }
    if (name == "S_OR_B64" && inst.src_count >= 2) {
        return (IsExecSrc(inst.src[0]) && IsSgprPair(inst.src[1], s_save)) ||
               (IsExecSrc(inst.src[1]) && IsSgprPair(inst.src[0], s_save));
    }
    return false;
}

bool IsElseFlipExecPair(const Inst& inst, u32 s_save) {
    const std::string_view name = inst.name ? inst.name : "";
    if (!IsExecDst(inst) || inst.src_count < 2) {
        return false;
    }
    if (name == "S_XOR_B64") {
        return (IsExecSrc(inst.src[0]) && IsSgprPair(inst.src[1], s_save)) ||
               (IsExecSrc(inst.src[1]) && IsSgprPair(inst.src[0], s_save));
    }
    if (name == "S_ANDN2_B64") {
        return IsSgprPair(inst.src[0], s_save) && IsExecSrc(inst.src[1]);
    }
    return false;
}

bool WritesAnyExecOrSave(const Inst& inst, u32 s_save) {
    if (WritesExec(inst)) {
        return true;
    }
    for (const InstOperand& dst : inst.dst) {
        if (IsDecodedDst(dst) && dst.field == OperandField::ScalarGPR &&
            (dst.code == s_save || dst.code == s_save + 1)) {
            return true;
        }
    }
    return false;
}

bool WritesNonVgpr(const Inst& inst) {
    if (inst.encoding == Encoding::SMRD || inst.encoding == Encoding::SOP1 ||
        inst.encoding == Encoding::SOP2 || inst.encoding == Encoding::SOPC ||
        inst.encoding == Encoding::SOPK || inst.encoding == Encoding::SOPP) {
        return true;
    }
    for (const InstOperand& dst : inst.dst) {
        if (IsDecodedDst(dst) && dst.field != OperandField::VectorGPR) {
            return true;
        }
    }
    return false;
}

bool InstUsesVgpr(const Inst& inst, u32 vreg) {
    for (u32 i = 0; i < inst.src_count; ++i) {
        if (inst.src[i].field == OperandField::VectorGPR && inst.src[i].code == vreg) {
            return true;
        }
    }
    return false;
}

/// Checks if a VGPR `vreg` may be live on entry to `taken_entries` by traversing reachable CFG
/// blocks (stopping along a path if `vreg` is overwritten before any use in a block).
bool VgprMayBeLiveIn(std::span<const Inst> insts, const Program& cfg,
                     const std::vector<u32>& taken_entries, u32 vreg) {
    std::vector<u8> visited(cfg.blocks.size(), 0);
    std::vector<u32> work;
    for (const u32 entry : taken_entries) {
        if (entry < cfg.blocks.size() && visited[entry] == 0) {
            visited[entry] = 1;
            work.push_back(entry);
        }
    }
    while (!work.empty()) {
        const u32 b = work.back();
        work.pop_back();
        const Block& blk = cfg.blocks[b];
        bool killed = false;
        for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
            if (InstUsesVgpr(insts[i], vreg)) {
                return true;
            }
            if (insts[i].dst_count != 0 && insts[i].dst[0].field == OperandField::VectorGPR &&
                insts[i].dst[0].code == vreg && !WritesNonVgpr(insts[i])) {
                killed = true;
                break;
            }
        }
        if (!killed) {
            for (const Edge& e : blk.succ) {
                if (e.target < cfg.blocks.size() && visited[e.target] == 0) {
                    visited[e.target] = 1;
                    work.push_back(e.target);
                }
            }
        }
    }
    return false;
}

/// Finds `S_AND_SAVEEXEC_B64 s_save, mask` near the end of `header`. Allows safe VGPR-only
/// instructions scheduled between `SAVEEXEC` and the branch as long as their written VGPRs
/// are not live in the taken (skip-then) arm.
u32 FindSaveExecInHeader(std::span<const Inst> insts, const Program& cfg, const Block& header,
                         const ExecLiftInfo& info, const std::vector<u32>& taken_blocks,
                         bool allow_scc0, u32& s_save_out) {
    std::vector<u32> inter_vgprs;
    for (u32 i = header.end_index + 1; i-- > header.begin_index;) {
        if (i >= insts.size()) {
            continue;
        }
        const Inst& inst = insts[i];
        const std::string_view name = inst.name ? inst.name : "";
        if (name.starts_with("S_CBRANCH_") || IsNopOrWait(inst)) {
            continue;
        }
        if (name == "S_AND_SAVEEXEC_B64" && info.skip_inst[i] == 0 && info.demote_inst[i] == 0 &&
            inst.dst_count != 0 && inst.dst[0].field == OperandField::ScalarGPR &&
            inst.dst[0].code + 1 < kSgprCount && inst.src_count >= 1) {
            const u32 s_save = inst.dst[0].code;
            for (const u32 v : inter_vgprs) {
                if (VgprMayBeLiveIn(insts, cfg, taken_blocks, v)) {
                    return NoBlock;
                }
            }
            s_save_out = s_save;
            return i;
        }
        if (WritesExec(inst) || ReadsRawExec(inst) || IsForbiddenCrossLane(inst) ||
            WritesNonVgpr(inst)) {
            return NoBlock;
        }
        if (allow_scc0) {
            // S_CBRANCH_SCC0 tests the SCC written by S_AND_SAVEEXEC_B64; safe VGPR ops don't
            // write SCC, already guaranteed by WritesNonVgpr.
        }
        for (const InstOperand& dst : inst.dst) {
            if (IsDecodedDst(dst) && dst.field == OperandField::VectorGPR) {
                inter_vgprs.push_back(dst.code);
            }
        }
    }
    return NoBlock;
}

/// Finds `S_OR_B64 exec, exec, s_save` or `S_MOV_B64 exec, s_save` at the start of `merge`.
bool FindRestoreInMerge(std::span<const Inst> insts, const Block& merge, u32 s_save,
                        const ExecLiftInfo& info, u32& restore_idx_out) {
    for (u32 i = merge.begin_index; i <= merge.end_index && i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        if (IsNopOrWait(inst)) {
            continue;
        }
        if (info.skip_inst[i] == 0 && IsRestoreExecPair(inst, s_save)) {
            restore_idx_out = i;
            return true;
        }
        return false;
    }
    return false;
}

/// Checks if `s_save` or `s_save+1` is live *after* `restore_idx` in `merge`.
bool SavedMaskLiveAfterMerge(std::span<const Inst> insts, const Block& merge, u32 restore_idx,
                             u32 s_save, const Liveness& liveness, u32 merge_block) {
    RegMask live = liveness.live_out[merge_block];
    for (u32 i = merge.end_index + 1; i-- > restore_idx + 1;) {
        if (i >= insts.size()) {
            continue;
        }
        RegMask d, u;
        InstScalarDefUse(insts[i], d, u);
        for (u32 w = 0; w < 2; ++w) {
            live.words[w] = (live.words[w] & ~d.words[w]) | u.words[w];
        }
    }
    return live.Test(s_save) || live.Test(s_save + 1);
}

bool MatchElseHeader(const Node& taken_arm, std::span<const Inst> insts, const Program& cfg,
                     u32 merge, u32 header, u32 s_save, const ExecLiftInfo& info,
                     u32& else_hdr_out, u32& xor_idx_out) {
    if (taken_arm.kind != NodeKind::Sequence || taken_arm.children.size() != 2) {
        return false;
    }
    const Node& blk_node = taken_arm.children[0];
    const Node& if_node = taken_arm.children[1];
    if (blk_node.kind != NodeKind::Block || if_node.kind != NodeKind::If ||
        blk_node.block == NoBlock || if_node.block != blk_node.block) {
        return false;
    }
    const u32 else_hdr = blk_node.block;
    if (else_hdr >= cfg.blocks.size() ||
        (if_node.cond != BranchCond::Execz && if_node.cond != BranchCond::Scc0) ||
        if_node.merge != merge || if_node.children.size() != 2 ||
        !IsEmptyArm(if_node.children[0])) {
        return false;
    }
    const Block& blk = cfg.blocks[else_hdr];
    if (blk.succ.size() != 2 || blk.pred.size() != 1 || blk.pred[0] != header) {
        return false;
    }
    u32 found_xor = NoBlock;
    for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        const std::string_view name = inst.name ? inst.name : "";
        if (IsNopOrWait(inst) || name == "S_CBRANCH_EXECZ" || name == "S_CBRANCH_SCC0") {
            continue;
        }
        if (found_xor == NoBlock && info.skip_inst[i] == 0 && IsElseFlipExecPair(inst, s_save)) {
            found_xor = i;
            continue;
        }
        if (found_xor != NoBlock && !WritesAnyExecOrSave(inst, s_save) && !ReadsRawExec(inst) &&
            !IsForbiddenCrossLane(inst) && !WritesNonVgpr(inst)) {
            continue;
        }
        return false;
    }
    if (found_xor == NoBlock) {
        return false;
    }
    else_hdr_out = else_hdr;
    xor_idx_out = found_xor;
    return true;
}

bool CheckBranchSafety(std::span<const Inst> insts, const Program& cfg, const Liveness& liveness,
                       const std::vector<u32>& blocks, u32 s_save, u32 merge,
                       const ExecLiftInfo& info, ExecLiftStats* stats, bool& has_wqm,
                       bool& has_implicit_sample, u32 ignore_inst = NoBlock) {
    std::unordered_set<u32> block_set(blocks.begin(), blocks.end());
    RegMask defs_in_arm{};

    for (const u32 b : blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        const Block& blk = cfg.blocks[b];
        for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
            if (info.skip_inst[i] != 0 || i == ignore_inst) {
                continue;
            }
            const Inst& inst = insts[i];
            if (IsForbiddenCrossLane(inst)) {
                if (stats != nullptr) {
                    ++stats->rejected_cross_lane;
                }
                return false;
            }
            if (ReadsRawExec(inst)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_read;
                }
                return false;
            }
            if (WritesExec(inst) || info.demote_inst[i] != 0) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return false;
            }
            if (IsWqm(inst)) {
                has_wqm = true;
            }
            if (IsImplicitLodSample(inst)) {
                has_implicit_sample = true;
            }
            RegMask d, u;
            InstScalarDefUse(inst, d, u);
            if (d.Test(s_save) || d.Test(s_save + 1) || u.Test(s_save) || u.Test(s_save + 1)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return false;
            }
            defs_in_arm.Or(d);
        }
    }

    for (const u32 b : blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        for (const Edge& edge : cfg.blocks[b].succ) {
            if (edge.target == NoBlock || edge.target >= cfg.blocks.size() ||
                block_set.contains(edge.target)) {
                continue;
            }
            RegMask live = liveness.live_in[edge.target];
            if (edge.target == merge) {
                live.Clear(s_save);
                live.Clear(s_save + 1);
            } else if (live.Test(s_save) || live.Test(s_save + 1)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return false;
            }
            if (defs_in_arm.Overlaps(live)) {
                if (stats != nullptr) {
                    ++stats->rejected_live_out_sgpr;
                }
                return false;
            }
        }
    }
    return true;
}

bool MatchSiblingElseHeader(const Node& blk_node, const Node& if_node,
                            std::span<const Inst> insts, const Program& cfg, u32 header,
                            u32 expected_else_hdr, u32 s_save, const ExecLiftInfo& info,
                            u32& xor_idx_out) {
    if (blk_node.kind != NodeKind::Block || if_node.kind != NodeKind::If ||
        blk_node.block != expected_else_hdr || if_node.block != expected_else_hdr) {
        return false;
    }
    const u32 else_hdr = expected_else_hdr;
    if (else_hdr >= cfg.blocks.size() ||
        (if_node.cond != BranchCond::Execz && if_node.cond != BranchCond::Scc0) ||
        if_node.children.size() != 2 || !IsEmptyArm(if_node.children[0])) {
        return false;
    }
    const Block& blk = cfg.blocks[else_hdr];
    if (blk.succ.size() != 2) {
        return false;
    }
    bool has_header_pred = false;
    for (const u32 p : blk.pred) {
        if (p == header) {
            has_header_pred = true;
            break;
        }
    }
    if (!has_header_pred) {
        return false;
    }
    u32 found_xor = NoBlock;
    for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        const std::string_view name = inst.name ? inst.name : "";
        if (IsNopOrWait(inst) || name == "S_CBRANCH_EXECZ" || name == "S_CBRANCH_SCC0") {
            continue;
        }
        if (found_xor == NoBlock && info.skip_inst[i] == 0 && IsElseFlipExecPair(inst, s_save)) {
            found_xor = i;
            continue;
        }
        if (found_xor != NoBlock && !WritesAnyExecOrSave(inst, s_save) && !ReadsRawExec(inst) &&
            !IsForbiddenCrossLane(inst) && !WritesNonVgpr(inst)) {
            continue;
        }
        return false;
    }
    if (found_xor == NoBlock) {
        return false;
    }
    xor_idx_out = found_xor;
    return true;
}

void LiftLoop(Node& node, std::span<const Inst> insts, Program& cfg, const Liveness& liveness,
              ExecLiftInfo& info, ExecLiftStats* stats, bool lift_ifs, u32 enclosing_if_header,
              u32 enclosing_if_merge) {
    const u32 header = node.header;
    const u32 merge = node.merge;

    std::vector<u32> loop_blocks;
    CollectNodeBlocks(node, loop_blocks);
    std::sort(loop_blocks.begin(), loop_blocks.end());
    loop_blocks.erase(std::unique(loop_blocks.begin(), loop_blocks.end()), loop_blocks.end());
    std::unordered_set<u32> loop_set(loop_blocks.begin(), loop_blocks.end());

    bool has_exec_op = false;
    for (const u32 b : loop_blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        const Block& blk = cfg.blocks[b];
        if (blk.cond == BranchCond::Execz || blk.cond == BranchCond::Execnz) {
            has_exec_op = true;
            break;
        }
        for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
            if (info.skip_inst[i] == 0 && WritesExec(insts[i])) {
                has_exec_op = true;
                break;
            }
        }
        if (has_exec_op) {
            break;
        }
    }
    if (!has_exec_op) {
        return;
    }
    if (stats != nullptr) {
        ++stats->loop_candidates;
    }

    if (header >= cfg.blocks.size() || merge == NoBlock || merge >= cfg.blocks.size()) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }

    std::vector<u32> entry_preds;
    for (const u32 p : cfg.blocks[header].pred) {
        if (p < cfg.blocks.size() && cfg.IsReachable(p) && !loop_set.contains(p)) {
            entry_preds.push_back(p);
        }
    }
    if (entry_preds.size() != 1) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }
    const u32 preheader = entry_preds[0];
    const Block& pre_blk = cfg.blocks[preheader];

    bool preheader_is_if = false;
    u32 s_save = 0;
    u32 save_idx = NoBlock;
    if (pre_blk.succ.size() == 1) {
        for (u32 i = pre_blk.end_index + 1; i-- > pre_blk.begin_index;) {
            if (i >= insts.size()) {
                continue;
            }
            const Inst& inst = insts[i];
            const std::string_view name = inst.name ? inst.name : "";
            if (name == "S_MOV_B64" && info.skip_inst[i] == 0 && info.demote_inst[i] == 0 &&
                inst.dst_count != 0 && inst.dst[0].field == OperandField::ScalarGPR &&
                inst.dst[0].code + 1 < kSgprCount && inst.src_count >= 1 &&
                IsExecSrc(inst.src[0])) {
                const u32 cand = inst.dst[0].code;
                // Ensure s_save wasn't overwritten or read between save_idx and end of preheader.
                bool clobbered = false;
                for (u32 j = i + 1; j <= pre_blk.end_index && j < insts.size(); ++j) {
                    RegMask d, u;
                    InstScalarDefUse(insts[j], d, u);
                    if (d.Test(cand) || d.Test(cand + 1) || u.Test(cand) || u.Test(cand + 1)) {
                        clobbered = true;
                        break;
                    }
                }
                if (!clobbered) {
                    s_save = cand;
                    save_idx = i;
                }
                break;
            }
            if (WritesExec(inst) || ReadsRawExec(inst)) {
                break;
            }
        }
    } else if (lift_ifs && preheader == enclosing_if_header && merge == enclosing_if_merge &&
               pre_blk.succ.size() == 2 &&
               (pre_blk.cond == BranchCond::Execz || pre_blk.cond == BranchCond::Scc0) &&
               pre_blk.succ[0].target == merge && pre_blk.succ[1].target == header) {
        preheader_is_if = true;
        save_idx = FindSaveExecInHeader(insts, cfg, pre_blk, info, {merge},
                                        pre_blk.cond == BranchCond::Scc0, s_save);
    }

    if (save_idx == NoBlock) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }

    u32 restore_idx = NoBlock;
    if (!FindRestoreInMerge(insts, cfg.blocks[merge], s_save, info, restore_idx)) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }
    if (SavedMaskLiveAfterMerge(insts, cfg.blocks[merge], restore_idx, s_save, liveness, merge)) {
        if (stats != nullptr) {
            ++stats->rejected_exec_unbalanced;
        }
        return;
    }

    struct LiftedLoopBranch {
        u32 block = NoBlock;
        u32 inst = NoBlock;
        BranchCond cond = BranchCond::None;
    };
    std::vector<LiftedLoopBranch> branches;
    std::unordered_set<u32> matched_exec_insts;

    const auto is_valid_mask_op = [&](const InstOperand& op) {
        if (op.field == OperandField::VccLo) {
            return true;
        }
        if (op.field == OperandField::ScalarGPR && op.code + 1 < kSgprCount) {
            return op.code != s_save && op.code != s_save + 1 && op.code + 1 != s_save;
        }
        return false;
    };

    for (const u32 b : loop_blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        const Block& blk = cfg.blocks[b];
        u32 exec_idx = NoBlock;
        std::vector<u32> inter_vgprs;
        bool block_ok = true;

        for (u32 i = blk.end_index + 1; i-- > blk.begin_index;) {
            if (i >= insts.size() || info.skip_inst[i] != 0) {
                continue;
            }
            const Inst& inst = insts[i];
            const std::string_view name = inst.name ? inst.name : "";
            if (exec_idx == NoBlock) {
                if (name.starts_with("S_CBRANCH_") || name == "S_BRANCH" || IsNopOrWait(inst)) {
                    continue;
                }
                if (WritesExec(inst)) {
                    exec_idx = i;
                    continue;
                }
                if (ReadsRawExec(inst) || IsForbiddenCrossLane(inst) || WritesNonVgpr(inst) ||
                    inst.encoding == Encoding::EXP || IsMemoryOrResourceOp(inst)) {
                    // Only allow non-EXEC-writing blocks if there is no EXEC write anywhere in blk.
                    exec_idx = NoBlock;
                    inter_vgprs.clear();
                    break;
                }
                for (const InstOperand& dst : inst.dst) {
                    if (IsDecodedDst(dst) && dst.field == OperandField::VectorGPR) {
                        inter_vgprs.push_back(dst.code);
                    }
                }
            } else if (WritesExec(inst)) {
                block_ok = false;
                break;
            }
        }
        if (!block_ok) {
            if (stats != nullptr) {
                ++stats->rejected_exec_unbalanced;
            }
            return;
        }
        // Also scan forward up to exec_idx (if exec_idx == NoBlock, scan whole block) for any
        // WritesExec that might have been preceded by non-VGPR ops.
        if (exec_idx == NoBlock) {
            for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
                if (info.skip_inst[i] == 0 && WritesExec(insts[i])) {
                    if (stats != nullptr) {
                        ++stats->rejected_exec_unbalanced;
                    }
                    return;
                }
            }
            if (blk.cond == BranchCond::Execz || blk.cond == BranchCond::Execnz) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return;
            }
            continue;
        }

        if (blk.succ.size() != 2 ||
            (blk.cond != BranchCond::Execz && blk.cond != BranchCond::Execnz &&
             blk.cond != BranchCond::Scc0 && blk.cond != BranchCond::Scc1)) {
            if (stats != nullptr) {
                ++stats->rejected_shape;
            }
            return;
        }

        const Inst& ein = insts[exec_idx];
        const std::string_view ename = ein.name ? ein.name : "";
        const bool is_zero_branch = blk.cond == BranchCond::Execz || blk.cond == BranchCond::Scc0;
        const u32 exit_target = is_zero_branch ? blk.succ[0].target : blk.succ[1].target;
        if (exit_target != merge) {
            if (stats != nullptr) {
                ++stats->rejected_shape;
            }
            return;
        }
        for (const u32 v : inter_vgprs) {
            if (VgprMayBeLiveIn(insts, cfg, {exit_target}, v)) {
                if (stats != nullptr) {
                    ++stats->rejected_shape;
                }
                return;
            }
        }

        BranchCond new_cond = BranchCond::None;
        if (ename == "S_AND_B64" && IsExecDst(ein) && ein.src_count >= 2) {
            const InstOperand* mask_op = nullptr;
            if (IsExecSrc(ein.src[0]) && is_valid_mask_op(ein.src[1])) {
                mask_op = &ein.src[1];
            } else if (IsExecSrc(ein.src[1]) && is_valid_mask_op(ein.src[0])) {
                mask_op = &ein.src[0];
            }
            if (mask_op == nullptr || liveness.live_out[b].Test(kSccBit)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return;
            }
            new_cond = is_zero_branch ? BranchCond::LaneFalse : BranchCond::LaneTrue;
        } else if (ename == "S_ANDN2_B64" && IsExecDst(ein) && ein.src_count >= 2 &&
                   IsExecSrc(ein.src[0]) && is_valid_mask_op(ein.src[1]) &&
                   !liveness.live_out[b].Test(kSccBit)) {
            new_cond = is_zero_branch ? BranchCond::LaneTrue : BranchCond::LaneFalse;
        } else if (IsCmpx(ein) &&
                   (ein.dst_count == 0 || ein.dst[0].field == OperandField::ExecLo) &&
                   (blk.cond == BranchCond::Execz || blk.cond == BranchCond::Execnz)) {
            new_cond = (blk.cond == BranchCond::Execz) ? BranchCond::LaneFalse
                                                       : BranchCond::LaneTrue;
        } else {
            if (stats != nullptr) {
                ++stats->rejected_exec_unbalanced;
            }
            return;
        }

        matched_exec_insts.insert(exec_idx);
        branches.push_back(LiftedLoopBranch{b, exec_idx, new_cond});
    }

    if (branches.empty()) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }

    // Safety checks across all loop blocks (ignoring the matched EXEC-branch instructions).
    RegMask defs_in_loop{};
    bool has_wqm = false;
    bool has_implicit_sample = false;

    for (const u32 b : loop_blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        const Block& blk = cfg.blocks[b];
        for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
            if (info.skip_inst[i] != 0 || matched_exec_insts.contains(i)) {
                continue;
            }
            const Inst& inst = insts[i];
            if (IsForbiddenCrossLane(inst)) {
                if (stats != nullptr) {
                    ++stats->rejected_cross_lane;
                }
                return;
            }
            if (ReadsRawExec(inst)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_read;
                }
                return;
            }
            if (WritesExec(inst) || info.demote_inst[i] != 0) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return;
            }
            if (IsWqm(inst)) {
                has_wqm = true;
            }
            if (IsImplicitLodSample(inst)) {
                has_implicit_sample = true;
            }
            RegMask d, u;
            InstScalarDefUse(inst, d, u);
            if (d.Test(s_save) || d.Test(s_save + 1) || u.Test(s_save) || u.Test(s_save + 1)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return;
            }
            defs_in_loop.Or(d);
        }
    }

    if (has_wqm && has_implicit_sample) {
        if (stats != nullptr) {
            ++stats->rejected_wqm_sample;
        }
        return;
    }

    for (const u32 b : loop_blocks) {
        if (b >= cfg.blocks.size()) {
            continue;
        }
        for (const Edge& edge : cfg.blocks[b].succ) {
            if (edge.target == NoBlock || edge.target >= cfg.blocks.size() ||
                loop_set.contains(edge.target)) {
                continue;
            }
            RegMask live = liveness.live_in[edge.target];
            if (edge.target == merge) {
                live.Clear(s_save);
                live.Clear(s_save + 1);
            } else if (live.Test(s_save) || live.Test(s_save + 1)) {
                if (stats != nullptr) {
                    ++stats->rejected_exec_unbalanced;
                }
                return;
            }
            if (defs_in_loop.Overlaps(live)) {
                if (stats != nullptr) {
                    ++stats->rejected_live_out_sgpr;
                }
                return;
            }
        }
    }

    for (const LiftedLoopBranch& br : branches) {
        info.block_branch_inst[br.block] = br.inst;
        info.skip_inst[br.inst] = 1;
        cfg.blocks[br.block].cond = br.cond;
    }
    if (header < info.lifted_loop_header.size()) {
        info.lifted_loop_header[header] = 1;
    }
    if (!preheader_is_if) {
        info.skip_inst[save_idx] = 1;
        info.skip_inst[restore_idx] = 1;
    }
    if (stats != nullptr) {
        ++stats->loop_lifted;
    }
}

void LiftNode(Node& node, std::span<const Inst> insts, Program& cfg, const Liveness& liveness,
              ExecLiftInfo& info, ExecLiftStats* stats, bool& cfg_changed, bool lift_ifs,
              bool lift_loops, u32 enclosing_if_header = NoBlock,
              u32 enclosing_if_merge = NoBlock) {
    if (node.kind == NodeKind::If && node.children.size() == 2 &&
        (node.cond == BranchCond::Execz || node.cond == BranchCond::Scc0) &&
        IsEmptyArm(node.children[0])) {
        LiftNode(node.children[0], insts, cfg, liveness, info, stats, cfg_changed, lift_ifs,
                 lift_loops);
        LiftNode(node.children[1], insts, cfg, liveness, info, stats, cfg_changed, lift_ifs,
                 lift_loops, node.block, node.merge);
    } else {
        for (Node& child : node.children) {
            LiftNode(child, insts, cfg, liveness, info, stats, cfg_changed, lift_ifs, lift_loops);
        }
    }
    if (node.kind == NodeKind::Loop && lift_loops) {
        LiftLoop(node, insts, cfg, liveness, info, stats, lift_ifs, enclosing_if_header,
                 enclosing_if_merge);
        return;
    }
    if (!lift_ifs) {
        return;
    }
    if (node.kind == NodeKind::Sequence) {
        // Recognize sibling fallthrough if/else:
        // [k]: If(header, merge=else_hdr, taken=empty, fallthrough=then_body)
        // [k+1]: Block(else_hdr)
        // [k+2]: If(else_hdr, merge=merge, taken=empty, fallthrough=else_body)
        for (size_t k = 0; k + 2 < node.children.size(); ++k) {
            Node& first_if = node.children[k];
            Node& else_blk = node.children[k + 1];
            Node& second_if = node.children[k + 2];
            if (first_if.kind != NodeKind::If || first_if.children.size() != 2 ||
                (first_if.cond != BranchCond::Execz && first_if.cond != BranchCond::Scc0) ||
                !IsEmptyArm(first_if.children[0])) {
                continue;
            }
            const u32 header = first_if.block;
            const u32 else_hdr = first_if.merge;
            if (header >= cfg.blocks.size() || else_hdr >= cfg.blocks.size() ||
                cfg.blocks[header].succ.size() != 2) {
                continue;
            }
            std::vector<u32> taken_entries{else_hdr};
            u32 s_save = 0;
            const u32 saveexec_idx = FindSaveExecInHeader(
                insts, cfg, cfg.blocks[header], info, taken_entries,
                first_if.cond == BranchCond::Scc0, s_save);
            if (saveexec_idx == NoBlock) {
                continue;
            }
            u32 xor_idx = NoBlock;
            if (!MatchSiblingElseHeader(else_blk, second_if, insts, cfg, header, else_hdr,
                                        s_save, info, xor_idx)) {
                continue;
            }
            std::vector<u32> then_blocks;
            CollectNodeBlocks(first_if.children[1], then_blocks);
            // Every predecessor of else_hdr must be either `header` or inside `then_blocks`.
            bool external_pred = false;
            for (const u32 p : cfg.blocks[else_hdr].pred) {
                if (p != header &&
                    std::find(then_blocks.begin(), then_blocks.end(), p) == then_blocks.end()) {
                    external_pred = true;
                    break;
                }
            }
            if (external_pred) {
                continue;
            }
            const u32 merge = second_if.merge;
            if (stats != nullptr) {
                ++stats->if_candidates;
            }
            u32 restore_idx = NoBlock;
            if (merge != NoBlock && merge < cfg.blocks.size()) {
                if (!FindRestoreInMerge(insts, cfg.blocks[merge], s_save, info, restore_idx)) {
                    if (stats != nullptr) {
                        ++stats->rejected_shape;
                    }
                    continue;
                }
                if (SavedMaskLiveAfterMerge(insts, cfg.blocks[merge], restore_idx, s_save,
                                            liveness, merge)) {
                    if (stats != nullptr) {
                        ++stats->rejected_exec_unbalanced;
                    }
                    continue;
                }
            }
            std::vector<u32> else_blocks{else_hdr};
            CollectNodeBlocks(second_if.children[1], else_blocks);
            bool has_wqm = false;
            bool has_implicit_sample = false;
            if (!CheckBranchSafety(insts, cfg, liveness, then_blocks, s_save, merge, info, stats,
                                   has_wqm, has_implicit_sample) ||
                !CheckBranchSafety(insts, cfg, liveness, else_blocks, s_save, merge, info, stats,
                                   has_wqm, has_implicit_sample, xor_idx)) {
                continue;
            }
            if (has_wqm && has_implicit_sample) {
                if (stats != nullptr) {
                    ++stats->rejected_wqm_sample;
                }
                continue;
            }

            info.skip_inst[saveexec_idx] = 1;
            info.skip_inst[xor_idx] = 1;
            if (restore_idx != NoBlock) {
                info.skip_inst[restore_idx] = 1;
            }
            info.block_branch_inst[header] = saveexec_idx;
            cfg.blocks[header].cond = BranchCond::LaneFalse;
            first_if.cond = BranchCond::LaneFalse;
            first_if.merge = merge;

            // Redirect edges from then_blocks that fell through to else_hdr -> merge.
            for (const u32 tb : then_blocks) {
                if (tb >= cfg.blocks.size()) {
                    continue;
                }
                for (Edge& e : cfg.blocks[tb].succ) {
                    if (e.target == else_hdr) {
                        e.target = merge;
                        auto& eh_preds = cfg.blocks[else_hdr].pred;
                        eh_preds.erase(std::remove(eh_preds.begin(), eh_preds.end(), tb),
                                       eh_preds.end());
                        if (merge < cfg.blocks.size()) {
                            cfg.blocks[merge].pred.push_back(tb);
                        }
                    }
                }
            }

            Block& eh = cfg.blocks[else_hdr];
            const Edge fallthrough = eh.succ[1];
            eh.cond = BranchCond::None;
            eh.succ.clear();
            eh.succ.push_back(Edge{fallthrough.target, EdgeKind::Taken, false});
            if (merge < cfg.blocks.size() && fallthrough.target != merge) {
                auto& m_preds = cfg.blocks[merge].pred;
                m_preds.erase(std::remove(m_preds.begin(), m_preds.end(), else_hdr), m_preds.end());
            }

            Node else_arm{NodeKind::Sequence};
            else_arm.children.push_back(std::move(else_blk));
            else_arm.children.push_back(std::move(second_if.children[1]));
            first_if.children[0] = std::move(else_arm);
            node.children.erase(node.children.begin() + ptrdiff_t(k + 1),
                                node.children.begin() + ptrdiff_t(k + 3));
            cfg_changed = true;
            if (stats != nullptr) {
                ++stats->if_else_lifted;
            }
        }
    }
    if (node.kind != NodeKind::If || node.block >= cfg.blocks.size() ||
        node.children.size() != 2) {
        return;
    }
    if (node.cond != BranchCond::Execz && node.cond != BranchCond::Execnz &&
        node.cond != BranchCond::Scc0) {
        return;
    }
    if (stats != nullptr) {
        ++stats->if_candidates;
    }

    const u32 header = node.block;
    const u32 merge = node.merge;
    if (cfg.blocks[header].succ.size() != 2) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }

    std::vector<u32> taken_blocks;
    if (node.cond == BranchCond::Execz || node.cond == BranchCond::Scc0) {
        CollectNodeBlocks(node.children[0], taken_blocks);
        if (merge < cfg.blocks.size()) {
            taken_blocks.push_back(merge);
        }
    } else {
        CollectNodeBlocks(node.children[1], taken_blocks);
        if (merge < cfg.blocks.size()) {
            taken_blocks.push_back(merge);
        }
    }

    u32 s_save = 0;
    const u32 saveexec_idx =
        FindSaveExecInHeader(insts, cfg, cfg.blocks[header], info, taken_blocks,
                             node.cond == BranchCond::Scc0, s_save);
    if (saveexec_idx == NoBlock) {
        if (stats != nullptr) {
            ++stats->rejected_shape;
        }
        return;
    }

    bool is_if_else = false;
    u32 else_hdr = NoBlock;
    u32 xor_idx = NoBlock;
    const Node* then_node = nullptr;
    const Node* else_node = nullptr;

    if (node.cond == BranchCond::Execz || node.cond == BranchCond::Scc0) {
        then_node = &node.children[1];
        if (!IsEmptyArm(node.children[0])) {
            if (MatchElseHeader(node.children[0], insts, cfg, merge, header, s_save, info, else_hdr,
                                xor_idx)) {
                is_if_else = true;
                else_node = &node.children[0].children[1].children[1];
            } else {
                if (stats != nullptr) {
                    ++stats->rejected_shape;
                }
                return;
            }
        }
    } else {
        if (!IsEmptyArm(node.children[1])) {
            if (stats != nullptr) {
                ++stats->rejected_shape;
            }
            return;
        }
        then_node = &node.children[0];
    }

    u32 restore_idx = NoBlock;
    if (merge != NoBlock && merge < cfg.blocks.size()) {
        if (!FindRestoreInMerge(insts, cfg.blocks[merge], s_save, info, restore_idx)) {
            if (stats != nullptr) {
                ++stats->rejected_shape;
            }
            return;
        }
        if (SavedMaskLiveAfterMerge(insts, cfg.blocks[merge], restore_idx, s_save, liveness,
                                    merge)) {
            if (stats != nullptr) {
                ++stats->rejected_exec_unbalanced;
            }
            return;
        }
    }

    std::vector<u32> then_blocks;
    CollectNodeBlocks(*then_node, then_blocks);
    std::vector<u32> else_blocks;
    if (is_if_else) {
        CollectNodeBlocks(*else_node, else_blocks);
    }

    bool has_wqm = false;
    bool has_implicit_sample = false;
    if (!CheckBranchSafety(insts, cfg, liveness, then_blocks, s_save, merge, info, stats, has_wqm,
                           has_implicit_sample)) {
        return;
    }
    if (is_if_else &&
        !CheckBranchSafety(insts, cfg, liveness, else_blocks, s_save, merge, info, stats, has_wqm,
                           has_implicit_sample)) {
        return;
    }
    if (has_wqm && has_implicit_sample) {
        if (stats != nullptr) {
            ++stats->rejected_wqm_sample;
        }
        return;
    }

    info.skip_inst[saveexec_idx] = 1;
    if (restore_idx != NoBlock) {
        info.skip_inst[restore_idx] = 1;
    }
    info.block_branch_inst[header] = saveexec_idx;
    const BranchCond lifted_cond =
        node.cond == BranchCond::Execnz ? BranchCond::LaneTrue : BranchCond::LaneFalse;
    cfg.blocks[header].cond = lifted_cond;
    node.cond = lifted_cond;

    if (is_if_else) {
        info.skip_inst[xor_idx] = 1;
        Block& eh = cfg.blocks[else_hdr];
        const Edge fallthrough = eh.succ[1];
        eh.cond = BranchCond::None;
        eh.succ.clear();
        eh.succ.push_back(Edge{fallthrough.target, EdgeKind::Taken, false});
        if (merge < cfg.blocks.size() && fallthrough.target != merge) {
            auto& preds = cfg.blocks[merge].pred;
            preds.erase(std::remove(preds.begin(), preds.end(), else_hdr), preds.end());
        }
        Node else_body = std::move(node.children[0].children[1].children[1]);
        node.children[0].children[1] = std::move(else_body);
        cfg_changed = true;
        if (stats != nullptr) {
            ++stats->if_else_lifted;
        }
    } else if (stats != nullptr) {
        ++stats->if_lifted;
    }
}

bool HasFragmentExport(std::span<const Inst> insts) {
    for (const Inst& inst : insts) {
        if (inst.encoding == Encoding::EXP && inst.control.exp.target <= 9) {
            return true;
        }
    }
    return false;
}

bool IsPureKillBlock(std::span<const Inst> insts, const Block& blk) {
    if (!blk.succ.empty()) {
        return false;
    }
    for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        const std::string_view name = inst.name ? inst.name : "";
        if (IsNopOrWait(inst) || name == "S_ENDPGM") {
            continue;
        }
        if (inst.encoding == Encoding::EXP && inst.control.exp.en == 0) {
            continue;
        }
        return false;
    }
    return true;
}

bool IsTopLevelKillWrite(const Inst& inst) {
    if (IsCmpx(inst)) {
        return inst.dst_count == 0 || inst.dst[0].field == OperandField::ExecLo;
    }
    const std::string_view name = inst.name ? inst.name : "";
    return (name == "S_AND_B64" || name == "S_ANDN2_B64") && IsExecDst(inst) &&
           inst.src_count >= 2 && IsExecSrc(inst.src[0]);
}

bool RemoveKillBranchInTree(Node& node, u32 block_id) {
    for (size_t i = 0; i < node.children.size(); ++i) {
        Node& child = node.children[i];
        if (child.kind == NodeKind::If && child.block == block_id && child.children.size() == 2) {
            Node kept = std::move(child.children[1]);
            child = std::move(kept);
            return true;
        }
        if (RemoveKillBranchInTree(child, block_id)) {
            return true;
        }
    }
    return false;
}

bool SubsequentHelperLanesSafe(std::span<const Inst> insts, const Program& cfg, u32 start_block,
                                 u32 after_inst, const ExecLiftInfo& info) {
    std::vector<u8> visited(cfg.blocks.size(), 0);
    std::vector<u32> work{start_block};
    visited[start_block] = 1;
    while (!work.empty()) {
        const u32 b = work.back();
        work.pop_back();
        const Block& blk = cfg.blocks[b];
        const u32 begin = (b == start_block) ? (after_inst + 1) : blk.begin_index;
        for (u32 i = begin; i <= blk.end_index && i < insts.size(); ++i) {
            if (info.skip_inst[i] != 0) {
                continue;
            }
            const Inst& inst = insts[i];
            const std::string_view name = inst.name ? inst.name : "";
            if (IsForbiddenCrossLane(inst) || ReadsRawExec(inst) ||
                name == "S_CBRANCH_VCCZ" || name == "S_CBRANCH_VCCNZ" ||
                name.starts_with("S_BCNT1") || name.starts_with("S_FF1")) {
                return false;
            }
        }
        for (const Edge& e : blk.succ) {
            if (e.target < cfg.blocks.size() && visited[e.target] == 0) {
                visited[e.target] = 1;
                work.push_back(e.target);
            }
        }
    }
    return true;
}

bool LiftEarlyDemotes(std::span<const Inst> insts, Program& cfg, const LoopInfo& loops,
                      Tree& tree, const Liveness& liveness, ExecLiftInfo& info,
                      ExecLiftStats* stats) {
    if (!HasFragmentExport(insts)) {
        return false;
    }
    // Never lift demote if EXEC is ever restored in the program (conservative against restore
    // reviving killed lanes).
    for (u32 i = 0; i < insts.size(); ++i) {
        if (info.skip_inst[i] != 0) {
            continue;
        }
        const Inst& inst = insts[i];
        if (IsSaveExec(inst)) {
            return false;
        }
        const std::string_view name = inst.name ? inst.name : "";
        if ((name == "S_OR_B64" || name == "S_MOV_B64") && IsExecDst(inst)) {
            return false;
        }
    }

    bool demote_cfg_changed = false;
    for (u32 b = 0; b < cfg.blocks.size(); ++b) {
        if (!cfg.IsReachable(b) || loops.IsHeader(b)) {
            continue;
        }
        Block& blk = cfg.blocks[b];
        bool pred_divergent = false;
        for (const u32 p : blk.pred) {
            if (p < cfg.blocks.size() && cfg.blocks[p].divergent) {
                pred_divergent = true;
                break;
            }
        }
        if (pred_divergent) {
            continue;
        }

        u32 kill_idx = NoBlock;
        bool valid = true;
        for (u32 i = blk.begin_index; i <= blk.end_index && i < insts.size(); ++i) {
            if (info.skip_inst[i] != 0) {
                continue;
            }
            const Inst& inst = insts[i];
            if (WritesExec(inst)) {
                if (kill_idx != NoBlock || !IsTopLevelKillWrite(inst)) {
                    valid = false;
                    break;
                }
                kill_idx = i;
            } else if (kill_idx != NoBlock && ReadsRawExec(inst)) {
                valid = false;
                break;
            }
        }
        if (!valid || kill_idx == NoBlock) {
            continue;
        }
        // If S_AND*_B64 writes SCC, ensure SCC is not live out of this block.
        if (!IsCmpx(insts[kill_idx]) && liveness.live_out[b].Test(kSccBit)) {
            continue;
        }
        if (!SubsequentHelperLanesSafe(insts, cfg, b, kill_idx, info)) {
            continue;
        }

        if (blk.cond == BranchCond::Execz && blk.succ.size() == 2) {
            const u32 kill_target = blk.succ[0].target;
            const u32 keep_target = blk.succ[1].target;
            if (kill_target >= cfg.blocks.size() || !IsPureKillBlock(insts, cfg.blocks[kill_target]) ||
                cfg.blocks[kill_target].pred.size() != 1) {
                continue;
            }
            if (!RemoveKillBranchInTree(tree.root, b)) {
                continue;
            }
            info.demote_inst[kill_idx] = 1;
            blk.cond = BranchCond::None;
            blk.succ.clear();
            blk.succ.push_back(Edge{keep_target, EdgeKind::Taken, false});
            cfg.blocks[kill_target].pred.clear();
            cfg.blocks[kill_target].unreachable = true;
            ++cfg.unreachable_blocks;
            demote_cfg_changed = true;
            if (stats != nullptr) {
                ++stats->demote_lifted;
            }
        } else if (blk.cond != BranchCond::Execz && blk.cond != BranchCond::Execnz) {
            info.demote_inst[kill_idx] = 1;
            if (stats != nullptr) {
                ++stats->demote_lifted;
            }
        }
    }
    return demote_cfg_changed;
}

} // namespace

void LiftStructuredExec(std::span<const Inst> insts, Program& cfg, Dominators& dominators,
                        const LoopInfo& loops, Tree& tree, ExecLiftInfo& out,
                        ExecLiftStats* stats, bool lift_ifs, bool lift_loops) {
    out.skip_inst.assign(insts.size(), 0);
    out.demote_inst.assign(insts.size(), 0);
    out.block_branch_inst.assign(cfg.blocks.size(), NoBlock);
    out.lifted_loop_header.assign(cfg.blocks.size(), 0);
    if (tree.fallback) {
        return;
    }

    const Liveness liveness = ComputeScalarLiveness(insts, cfg);
    bool cfg_changed = false;
    LiftNode(tree.root, insts, cfg, liveness, out, stats, cfg_changed, lift_ifs, lift_loops);
    if (cfg_changed) {
        (void)ComputeDominators(cfg, dominators);
    }
    AnalyzeExec(insts, cfg, nullptr, out.skip_inst, out.demote_inst);
    if (lift_ifs && LiftEarlyDemotes(insts, cfg, loops, tree, liveness, out, stats)) {
        (void)ComputeDominators(cfg, dominators);
    }
    AnalyzeExec(insts, cfg, nullptr, out.skip_inst, out.demote_inst);
}

} // namespace GcnV2::Cfg
