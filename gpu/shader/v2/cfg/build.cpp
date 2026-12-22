// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: bytes of a decoded program -> basic blocks and edges.
#include "shader/v2/cfg/cfg.h"

#include <algorithm>
#include <string_view>

namespace GcnV2::Cfg {

namespace {

using GcnV2::Inst;
using GcnV2::OperandField;

bool Is(const Inst& inst, std::string_view name) {
    return std::string_view{inst.name} == name;
}

bool IsCmpx(const Inst& inst) {
    const std::string_view name{inst.name};
    return name.starts_with("V_CMPX") || name.starts_with("V_CMPSX");
}

struct Flow {
    bool terminator = false;
    bool conditional = false;
    bool end = false;
    bool returns = false; ///< s_swappc: the block after the call is reachable on return
    BranchCond cond = BranchCond::None;
    u32 target = NoBlock;
};

[[nodiscard]] s64 BranchTarget(const Inst& inst, u32 pc) {
    return s64(pc) + s64(inst.control.sopp.simm) * 4 + 4;
}

/// The target of s_setpc_b64 in the s_getpc_b64 / s_add_u32|s_sub_u32 / s_setpc_b64 pattern the
/// PS4 compiler emits for position-independent jumps. NoBlock when the pattern does not match.
u32 SetPcTarget(std::span<const Inst> insts, std::span<const u32> pc_of, u32 index) {
    if (index < 3) {
        return NoBlock;
    }
    const Inst& getpc = insts[index - 3];
    const Inst& arith = insts[index - 2];
    const Inst& setpc = insts[index];
    if (!Is(getpc, "S_GETPC_B64") || !Is(setpc, "S_SETPC_B64") ||
        (!Is(arith, "S_ADD_U32") && !Is(arith, "S_SUB_U32"))) {
        return NoBlock;
    }
    if (getpc.dst_count == 0 || arith.dst_count == 0 || setpc.src_count == 0 ||
        arith.src_count < 2) {
        return NoBlock;
    }
    if (getpc.dst[0].field != OperandField::ScalarGPR ||
        arith.dst[0].field != OperandField::ScalarGPR ||
        setpc.src[0].field != OperandField::ScalarGPR ||
        arith.src[0].field != OperandField::ScalarGPR ||
        getpc.dst[0].code != setpc.src[0].code || arith.dst[0].code != setpc.src[0].code ||
        arith.src[0].code != getpc.dst[0].code ||
        arith.src[1].field != OperandField::LiteralConst) {
        return NoBlock;
    }
    // The literal is a signed 32-bit offset; s64(u32) would turn -16 into 4294967280.
    const s64 literal = s64(s32(arith.src[1].code));
    const s64 offset = Is(arith, "S_ADD_U32") ? literal : -literal;
    const s64 base = s64(pc_of[index - 3]) + s64(getpc.length);
    return u32((base + offset) & ~s64(3));
}

void CountFlow(const Inst& inst, FlowCounts& counts) {
    const std::string_view name{inst.name};
    if (name == "S_BRANCH") {
        ++counts.s_branch;
    } else if (name == "S_CBRANCH_SCC0") {
        ++counts.s_cbranch_scc0;
    } else if (name == "S_CBRANCH_SCC1") {
        ++counts.s_cbranch_scc1;
    } else if (name == "S_CBRANCH_VCCZ") {
        ++counts.s_cbranch_vccz;
    } else if (name == "S_CBRANCH_VCCNZ") {
        ++counts.s_cbranch_vccnz;
    } else if (name == "S_CBRANCH_EXECZ") {
        ++counts.s_cbranch_execz;
    } else if (name == "S_CBRANCH_EXECNZ") {
        ++counts.s_cbranch_execnz;
    } else if (name == "S_SETPC_B64") {
        ++counts.s_setpc;
    } else if (name == "S_GETPC_B64") {
        ++counts.s_getpc;
    } else if (name == "S_SWAPPC_B64") {
        ++counts.s_swappc;
    } else if (name == "S_ENDPGM") {
        ++counts.s_endpgm;
    } else if (name == "S_CBRANCH_I_FORK" || name == "S_CBRANCH_G_FORK" ||
               name == "S_CBRANCH_JOIN") {
        ++counts.s_fork;
    } else if (name == "S_AND_SAVEEXEC_B64") {
        ++counts.saveexec;
    } else if (IsCmpx(inst)) {
        ++counts.cmpx;
    }
}

/// A short block that ends the program and is entered from several blocks (the
/// `exec = 0; exp null; s_endpgm` kill path a pixel shader jumps to from each early-out) gets a
/// copy per extra predecessor. The shared tail is not structured (it is reached from two
/// branches before their post-dominator) and the whole program would fall back to the state
/// machine, which is many times slower on the GPU; each copy is a plain exit of its branch.
/// With a single terminal block every branch merges there and nothing is copied.
void CopySharedTails(Program& out) {
    constexpr u32 TailCopyLimit = 16; // instructions
    const u32 original_count = u32(out.blocks.size());
    const auto terminals = std::ranges::count_if(
        out.blocks, [](const Block& block) { return block.succ.empty(); });
    if (terminals < 2) {
        return;
    }
    for (u32 b = 0; b < original_count; ++b) {
        const Block& tail = out.blocks[b];
        if (!tail.succ.empty() || tail.pred.size() < 2 ||
            tail.end_index - tail.begin_index > TailCopyLimit) {
            continue;
        }
        std::vector<u32> preds = tail.pred;
        std::ranges::sort(preds);
        preds.erase(std::unique(preds.begin(), preds.end()), preds.end());
        if (preds.size() < 2) {
            continue;
        }
        out.blocks[b].pred = {preds[0]};
        for (size_t i = 1; i < preds.size(); ++i) {
            const u32 copy = u32(out.blocks.size());
            Block clone = out.blocks[b];
            clone.pred = {preds[i]};
            out.blocks.push_back(std::move(clone));
            for (Edge& edge : out.blocks[preds[i]].succ) {
                if (edge.target == b) {
                    edge.target = copy;
                }
            }
        }
    }
    out.exit = u32(out.blocks.size());
}

} // namespace

bool Build(std::span<const Inst> insts, Program& out, BuildError* error) {
    out = Program{};
    const auto fail = [error](u32 pc, std::string message) {
        if (error != nullptr) {
            error->pc = pc;
            error->message = std::move(message);
        }
        return false;
    };
    if (insts.empty()) {
        out.exit = 0;
        out.index_to_pc.push_back(0);
        return true;
    }

    std::vector<u32> pc_of(insts.size() + 1, 0);
    std::vector<Flow> flows(insts.size());
    std::vector<u32> labels{0};
    u32 pc = 0;
    for (u32 i = 0; i < insts.size(); ++i) {
        const Inst& inst = insts[i];
        if (inst.length == 0) {
            return fail(pc, "zero-length instruction");
        }
        pc_of[i] = pc;
        Flow& flow = flows[i];
        CountFlow(inst, out.counts);
        const std::string_view name{inst.name};
        if (name == "S_BRANCH") {
            flow.terminator = true;
            flow.cond = BranchCond::None;
            flow.target = u32(BranchTarget(inst, pc));
            labels.push_back(flow.target);
            labels.push_back(pc + inst.length);
        } else if (name == "S_CBRANCH_SCC0" || name == "S_CBRANCH_SCC1" ||
                   name == "S_CBRANCH_VCCZ" || name == "S_CBRANCH_VCCNZ" ||
                   name == "S_CBRANCH_EXECZ" || name == "S_CBRANCH_EXECNZ") {
            flow.terminator = true;
            flow.conditional = true;
            flow.cond = name == "S_CBRANCH_SCC0"  ? BranchCond::Scc0
                        : name == "S_CBRANCH_SCC1" ? BranchCond::Scc1
                        : name == "S_CBRANCH_VCCZ" ? BranchCond::Vccz
                        : name == "S_CBRANCH_VCCNZ" ? BranchCond::Vccnz
                        : name == "S_CBRANCH_EXECZ" ? BranchCond::Execz
                                                    : BranchCond::Execnz;
            flow.target = u32(BranchTarget(inst, pc));
            labels.push_back(flow.target);
            labels.push_back(pc + inst.length);
        } else if (name == "S_SETPC_B64") {
            flow.terminator = true;
            flow.target = SetPcTarget(insts, pc_of, i);
            flow.cond = BranchCond::Indirect;
            if (flow.target == NoBlock) {
                ++out.counts.unresolved_indirect;
                return fail(pc, "s_setpc_b64 without the getpc/add pattern");
            }
            labels.push_back(flow.target);
            labels.push_back(pc + inst.length);
        } else if (name == "S_SWAPPC_B64") {
            // A call: the following block is the return path; the call target is an SGPR.
            flow.terminator = true;
            flow.returns = true;
            flow.cond = BranchCond::Indirect;
            labels.push_back(pc + inst.length);
        } else if (name == "S_ENDPGM") {
            flow.terminator = true;
            flow.end = true;
            flow.cond = BranchCond::End;
            labels.push_back(pc + inst.length);
        } else if (name == "S_CBRANCH_I_FORK" || name == "S_CBRANCH_G_FORK" ||
                   name == "S_CBRANCH_JOIN") {
            return fail(pc, "fork/join branch is not supported by the CFG");
        }
        pc += inst.length;
        if (pc < pc_of[i]) {
            return fail(pc_of[i], "code length overflow");
        }
    }
    pc_of[insts.size()] = pc;
    out.index_to_pc = pc_of;
    labels.push_back(pc);
    std::ranges::sort(labels);
    labels.erase(std::unique(labels.begin(), labels.end()), labels.end());

    const auto is_instruction_start = [&pc_of, pc](u32 address) {
        return address == pc || std::ranges::binary_search(pc_of, address);
    };
    for (size_t i = 0; i < flows.size(); ++i) {
        const Flow& flow = flows[i];
        if (!flow.terminator) {
            continue;
        }
        if (flow.target != NoBlock && flow.target > pc) {
            return fail(pc_of[i], "branch target past the end of the program");
        }
        if (flow.target != NoBlock && (flow.target & 3u) != 0) {
            return fail(pc_of[i], "branch target is not dword aligned");
        }
        if (flow.target != NoBlock && !is_instruction_start(flow.target)) {
            return fail(flow.target, "branch target is not an instruction boundary");
        }
    }

    // One block from each label to the next; the label at the end of the code is not a block.
    out.blocks.clear();
    std::vector<u32> block_pc;
    for (size_t i = 0; i + 1 < labels.size(); ++i) {
        if (labels[i] == pc) {
            continue;
        }
        if (labels[i] > labels[i + 1]) {
            return fail(labels[i], "labels are not ordered");
        }
        const u32 begin_index = u32(std::ranges::lower_bound(pc_of, labels[i]) - pc_of.begin());
        const u32 end_index =
            u32(std::ranges::lower_bound(pc_of, labels[i + 1]) - pc_of.begin()) - 1;
        if (begin_index >= insts.size() || end_index < begin_index) {
            return fail(labels[i], "empty basic block");
        }
        Block block;
        block.begin_pc = labels[i];
        block.end_pc = labels[i + 1];
        block.begin_index = begin_index;
        block.end_index = end_index;
        out.blocks.push_back(std::move(block));
        block_pc.push_back(labels[i]);
    }
    out.exit = u32(out.blocks.size());
    out.entry = out.blocks.empty() ? out.exit : 0;

    const auto block_at = [&block_pc](u32 address) -> u32 {
        const auto it = std::ranges::lower_bound(block_pc, address);
        if (it == block_pc.end() || *it != address) {
            return NoBlock;
        }
        return u32(it - block_pc.begin());
    };

    for (u32 b = 0; b < out.blocks.size(); ++b) {
        Block& block = out.blocks[b];
        const Flow& flow = flows[block.end_index];
        const auto add_edge = [&block](u32 target, EdgeKind kind) {
            block.succ.push_back(Edge{target, kind, false});
        };
        if (!flow.terminator) {
            if (block.end_pc < pc) {
                add_edge(block_at(block.end_pc), EdgeKind::Fallthrough);
            }
            continue;
        }
        block.cond = flow.cond;
        if (flow.end) {
            continue;
        }
        if (flow.returns) {
            const u32 target = block_at(block.end_pc);
            add_edge(target, target == NoBlock ? EdgeKind::End : EdgeKind::Fallthrough);
            continue;
        }
        if (flow.conditional) {
            // Both the taken target and the fallthrough stay live even when one of them is the
            // end of the code; only the setpc case below is a pure indirect exit.
            const u32 target = block_at(flow.target);
            const u32 fallthrough = block_at(block.end_pc);
            if (target == fallthrough) {
                add_edge(target, target == NoBlock ? EdgeKind::End : EdgeKind::Taken);
            } else {
                add_edge(target, target == NoBlock ? EdgeKind::End : EdgeKind::ConditionalTrue);
                add_edge(fallthrough,
                         fallthrough == NoBlock ? EdgeKind::End : EdgeKind::ConditionalFalse);
            }
            continue;
        }
        if (flow.target == NoBlock) {
            add_edge(NoBlock, EdgeKind::Indirect);
            continue;
        }
        const u32 target = block_at(flow.target);
        if (target == NoBlock) {
            // A branch to the end of the code: the program exits on that path.
            add_edge(NoBlock, EdgeKind::End);
        } else {
            add_edge(target, EdgeKind::Taken);
        }
    }

    for (u32 b = 0; b < out.blocks.size(); ++b) {
        for (const Edge& edge : out.blocks[b].succ) {
            if (edge.target < out.blocks.size()) {
                out.blocks[edge.target].pred.push_back(b);
            }
        }
    }
    CopySharedTails(out);

    // Reachability from the entry: blocks no path reaches stay in the graph but are marked.
    std::vector<u32> work{out.entry};
    if (out.entry < out.blocks.size()) {
        out.blocks[out.entry].unreachable = false;
    }
    std::vector<u8> seen(out.blocks.size(), 0);
    while (!work.empty()) {
        const u32 b = work.back();
        work.pop_back();
        if (b >= out.blocks.size() || seen[b] != 0) {
            continue;
        }
        seen[b] = 1;
        for (const Edge& edge : out.blocks[b].succ) {
            if (edge.target < out.blocks.size() && seen[edge.target] == 0) {
                work.push_back(edge.target);
            }
        }
    }
    out.unreachable_blocks = 0;
    for (u32 b = 0; b < out.blocks.size(); ++b) {
        out.blocks[b].unreachable = seen[b] == 0;
        if (seen[b] == 0) {
            ++out.unreachable_blocks;
        }
    }
    return true;
}

} // namespace GcnV2::Cfg
