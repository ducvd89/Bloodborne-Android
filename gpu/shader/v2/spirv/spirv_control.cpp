// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: structured control flow. The step-2 tree supplies the selection
// merge of every If and the loop merge of every Loop; the emitter adds one synthetic continue
// block per loop so a loop may have several back edges (OpLoopMerge has one continue target).
// A block may be the merge of only one construct, while the GCN CFG frequently joins several
// nested constructs at the same block: the later owners merge into an empty split block that
// branches to the shared one. Phis are emitted as deferred OpPhi nodes and patched once every
// SSA value exists.
#include <utility>

#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::ExitLabel() {
    if (exit_label_.value == 0) {
        exit_label_ = module_.OpLabel();
        module_.Name(exit_label_, "exit");
    }
    return exit_label_;
}

Sirit::Id Builder::BlockExit(u32 cfg_block) {
    if (cfg_block < cfg_.blocks.size()) {
        const u32 ir = program_.block_of_cfg[cfg_block];
        if (ir != Ir::NoBlock && ir < block_exit_labels_.size() &&
            block_exit_labels_[ir].value != 0) {
            return block_exit_labels_[ir];
        }
    }
    return CfgLabel(cfg_block);
}

Sirit::Id Builder::CfgLabel(u32 cfg_block) {
    if (cfg_block == Cfg::NoBlock || cfg_block >= cfg_.blocks.size() ||
        cfg_block == cfg_.exit) {
        return ExitLabel();
    }
    return cfg_labels_[cfg_block].value != 0 ? cfg_labels_[cfg_block] : ExitLabel();
}

bool Builder::IsLoopHeader(u32 cfg_block) const {
    return cfg_block < loops_.size() && loops_[cfg_block].header != Cfg::NoBlock;
}

Sirit::Id Builder::ContinueLabel(u32 header) {
    const auto it = continue_labels_.find(header);
    return it == continue_labels_.end() ? Sirit::Id{} : it->second;
}

void Builder::EnsureSplitMerge(u32 header) {
    if (header >= split_merges_.size() || split_merges_[header].value != 0) {
        return;
    }
    split_merges_[header] = module_.OpLabel();
    module_.Name(split_merges_[header], "split_merge_" + std::to_string(header));
}

u32 Builder::MergeOf(u32 header) const {
    return IsLoopHeader(header) ? loops_[header].merge : controls_[header].selection_merge;
}

Sirit::Id Builder::MergeLabel(u32 header) {
    if (header < split_merges_.size() && split_merges_[header].value != 0) {
        return split_merges_[header];
    }
    return CfgLabel(MergeOf(header));
}

Sirit::Id Builder::SelectionMergeLabel(u32 header) {
    return CfgLabel(header < controls_.size() ? controls_[header].selection_merge : Cfg::NoBlock);
}

/// The split header of the innermost construct that ends at `to_cfg` and contains `from_cfg`.
/// An edge to a shared merge leaves the innermost such construct, so it is that construct's
/// declared merge that the edge must name.
u32 Builder::SplitRedirectHeader(u32 from_cfg, u32 to_cfg) {
    // An exit edge has no target block; a construct that merges at the virtual exit shares the
    // one exit label and needs its split block just as much.
    const bool exit_edge = to_cfg == Cfg::NoBlock || to_cfg == cfg_.exit;
    // A plain branch to the header of an enclosing loop is a continue edge and stays one. A
    // construct that declares that header as its merge has a split block, and its edges are
    // redirected there like any other shared merge (the split then branches to the continue
    // target). The search below finds only such splits; without one the edge keeps the
    // continue target.
    u32 best = Cfg::NoBlock;
    for (u32 header = 0; header < split_merges_.size(); ++header) {
        if (split_merges_[header].value == 0 || !dominators_.Dominates(header, from_cfg)) {
            continue;
        }
        const u32 merge = MergeOf(header);
        if (exit_edge ? merge != cfg_.exit : merge != to_cfg) {
            continue;
        }
        if (best == Cfg::NoBlock || dominators_.depth[header] > dominators_.depth[best]) {
            best = header;
        }
    }
    return best;
}

u32 Builder::EnclosingSplit(u32 header) const {
    const u32 merge = MergeOf(header);
    const bool exit_merge = merge == Cfg::NoBlock || merge >= cfg_.blocks.size() ||
                            merge == cfg_.exit;
    u32 best = Cfg::NoBlock;
    for (u32 candidate = 0; candidate < split_merges_.size(); ++candidate) {
        if (candidate == header || split_merges_[candidate].value == 0 ||
            MergeOf(candidate) != merge) {
            continue;
        }
        if (!dominators_.Dominates(candidate, header)) {
            continue;
        }
        // Dominated by the shared merge means lying after it, outside the candidate construct.
        if (!exit_merge && dominators_.Dominates(merge, header)) {
            continue;
        }
        if (best == Cfg::NoBlock || dominators_.depth[candidate] > dominators_.depth[best]) {
            best = candidate;
        }
    }
    return best;
}

bool Builder::DeferredSplit(u32 header) const {
    // A split whose merge is an enclosing loop header cannot be placed before that header:
    // its dominator is the construct's own header inside the loop body, which comes later in
    // the binary. It is emitted after all blocks instead (its branch to the continue target
    // is then a backward branch).
    const u32 merge = MergeOf(header);
    return merge < cfg_.blocks.size() && IsLoopHeader(merge) &&
           dominators_.Dominates(merge, header);
}

void Builder::EmitSplitMerge(u32 header) {
    const Sirit::Id split = split_merges_[header];
    const u32 merge_cfg = MergeOf(header);
    split_emitted_[header] = 1;
    // The split block dominates the shared merge block when every edge to it comes from
    // this construct, so it is emitted right before that block: SPIR-V requires a block to
    // appear after its dominator.
    AddLabel(split);
    std::vector<Sirit::Id> values;
    const u32 ir_block =
        merge_cfg < cfg_.blocks.size() ? ir_of_cfg_[merge_cfg] : Ir::NoBlock;
    if (ir_block != Ir::NoBlock) {
        // The merge block gains the split block as a predecessor, so its phis need the
        // value that arrives through it. The split block collects the edges it took over in
        // a phi of its own, one per phi of the merge; split blocks of nested constructs
        // that branch here feed it the same way.
        const Ir::Block& merge = program_.blocks[ir_block];
        values.assign(merge.phis.size(), {});
        std::vector<u32> nested;
        for (u32 candidate = 0; candidate < split_merges_.size(); ++candidate) {
            if (split_merges_[candidate].value != 0 &&
                EnclosingSplit(candidate) == header) {
                nested.push_back(candidate);
            }
        }
        for (u32 i = 0; i < merge.phis.size(); ++i) {
            std::vector<Sirit::Id> parents;
            std::vector<u32> keys;
            for (const u32 pred : cfg_.blocks[merge_cfg].pred) {
                if (pred >= cfg_.blocks.size() || dominators_.reachable[pred] == 0 ||
                    program_.block_of_cfg[pred] == Ir::NoBlock ||
                    SplitRedirectHeader(pred, merge_cfg) != header) {
                    continue;
                }
                keys.push_back(pred);
                parents.push_back(BlockExit(pred));
            }
            for (const u32 candidate : nested) {
                keys.push_back(SplitKeyBase | candidate);
                parents.push_back(split_merges_[candidate]);
            }
            if (parents.empty()) {
                continue;
            }
            DeferredPhi record;
            record.ir_block = merge.order;
            record.phi_index = i;
            record.header = header;
            record.keys = keys;
            record.parents = parents;
            const Sirit::Id value =
                module_.DeferredOpPhi(TypeOf(merge.phis[i].type), record.parents);
            module_.Name(value, "split_phi_" + std::to_string(header) + "_" +
                                    std::to_string(i));
            values[i] = value;
            deferred_.push_back(std::move(record));
        }
    }
    split_values_[header] = std::move(values);
    // A split block is the merge of its construct, and a branch out of it must name the
    // merge of the next enclosing construct that ends at the same block: the validator
    // follows nested constructs one at a time. Without such a construct the shared block
    // is that merge.
    const u32 enclosing = EnclosingSplit(header);
    module_.OpBranch(enclosing != Cfg::NoBlock ? split_merges_[enclosing]
                                               : RealLabel(header, merge_cfg));
}

void Builder::EmitSplitMergesInOrder(std::vector<u32> headers) {
    std::vector<bool> pending(headers.size(), true);
    // A nested split branches to the split of its enclosing construct, so when every edge into
    // the enclosing split comes through it, the nested one dominates and must appear first.
    // Emit in enclosed-first order instead of header order, which is unrelated to nesting.
    size_t emitted = 0;
    while (emitted < headers.size()) {
        bool progress = false;
        for (size_t i = 0; i < headers.size(); ++i) {
            if (!pending[i]) {
                continue;
            }
            bool waiting = false;
            for (size_t j = 0; j < headers.size(); ++j) {
                if (pending[j] && headers[j] != headers[i] &&
                    EnclosingSplit(headers[j]) == headers[i]) {
                    waiting = true;
                    break;
                }
            }
            if (waiting) {
                continue;
            }
            EmitSplitMerge(headers[i]);
            pending[i] = false;
            ++emitted;
            progress = true;
        }
        if (!progress) {
            // No nesting cycle can occur, but a malformed tree must not silently drop blocks:
            // emit the rest in the order given.
            for (size_t i = 0; i < headers.size(); ++i) {
                if (pending[i]) {
                    EmitSplitMerge(headers[i]);
                    pending[i] = false;
                }
            }
            return;
        }
    }
}

void Builder::EmitSplitMerges(u32 merge_cfg) {
    std::vector<u32> headers;
    for (u32 header = 0; header < split_merges_.size(); ++header) {
        if (split_merges_[header].value == 0 || split_emitted_[header] != 0 ||
            MergeOf(header) != merge_cfg || DeferredSplit(header)) {
            continue;
        }
        headers.push_back(header);
    }
    EmitSplitMergesInOrder(std::move(headers));
}

void Builder::EmitDeferredSplitMerges() {
    std::vector<u32> headers;
    for (u32 header = 0; header < split_merges_.size(); ++header) {
        if (split_merges_[header].value == 0 || split_emitted_[header] != 0 ||
            !DeferredSplit(header)) {
            continue;
        }
        headers.push_back(header);
    }
    EmitSplitMergesInOrder(std::move(headers));
}

Sirit::Id Builder::RealLabel(u32 from_cfg, u32 to_cfg) {
    if (to_cfg == Cfg::NoBlock || to_cfg >= cfg_.blocks.size() || to_cfg == cfg_.exit) {
        return ExitLabel();
    }
    if (IsLoopHeader(to_cfg) && dominators_.Dominates(to_cfg, from_cfg)) {
        const Sirit::Id target = ContinueLabel(to_cfg);
        if (target.value != 0) {
            return target;
        }
    }
    return CfgLabel(to_cfg);
}

Sirit::Id Builder::BranchTarget(u32 from_cfg, u32 to_cfg) {
    const u32 split_header = SplitRedirectHeader(from_cfg, to_cfg);
    if (split_header != Cfg::NoBlock) {
        return split_merges_[split_header];
    }
    return RealLabel(from_cfg, to_cfg);
}

bool Builder::CollectControl(const Cfg::Node& node) {
    using Cfg::NodeKind;
    switch (node.kind) {
    case NodeKind::Sequence:
    case NodeKind::If:
    case NodeKind::Loop:
        break;
    case NodeKind::StateMachine:
        // The whole-function fallback: the emitter switches on a state variable instead of
        // relying on the structured tree. It has no selection/loop merges of its own.
        state_machine_ = true;
        return true;
    case NodeKind::Block:
    case NodeKind::Break:
    case NodeKind::Continue:
    case NodeKind::Exit:
        return true;
    }
    const auto claim_merge = [&](u32 header, u32 merge) {
        if (merge == Cfg::NoBlock) {
            return true;
        }
        // cfg.exit is a legal merge target and has no CFG block of its own; the last slot
        // of merge_owner_ tracks it (the vector has cfg.blocks.size() + 1 entries).
        if (merge > cfg_.blocks.size() || merge == header) {
            return Fail("merge_invalid", "block " + std::to_string(header) + " merge " +
                                             std::to_string(merge));
        }
        // A merge that is the header of an enclosing loop is a continue target: the loop is
        // entered before the construct, so its header never structurally dominates the merge.
        // Naming it directly would be an invalid selection/loop merge; every such construct
        // gets a split block, whose branch to the continue target is a structured exit.
        if (merge < cfg_.blocks.size() && IsLoopHeader(merge) &&
            dominators_.Dominates(merge, header)) {
            EnsureSplitMerge(header);
            return true;
        }
        u32& owner = merge_owner_[merge];
        if (owner == header) {
            return true;
        }
        if (owner == Cfg::NoBlock) {
            owner = header;
            return true;
        }
        // Two constructs join at the same block, and SPIR-V allows a block to be the merge of
        // exactly one of them. The first owner keeps the block; every later owner merges into an
        // empty block of its own that branches to the shared block. The constructs, their
        // dominance and their phis do not change. A loop must not take the block from an earlier
        // owner: its OpLoopMerge adds a structural edge header -> merge, and that edge would
        // bypass the earlier owner's split block, pulling the code after the shared merge into
        // that owner's construct.
        EnsureSplitMerge(header);
        return true;
    };
    if (node.kind == NodeKind::If && node.block < controls_.size()) {
        // A block carries one merge instruction, so a loop header cannot also be a selection
        // header. When the If's selection merge is not owned by another construct, the emitter
        // splits the header block: it ends with OpLoopMerge and a branch to a label holding
        // the block's instructions, which declares the selection merge. A selection merge a
        // construct already claimed (or a continue target that only a split block can name)
        // keeps the refusal: that needs a second split block the emitter does not build here.
        const bool split_loop =
            controls_[node.block].loop_header != Cfg::NoBlock && node.merge != Cfg::NoBlock &&
            node.merge != MergeOf(node.block);
        if (split_loop) {
            const bool shared =
                node.merge >= cfg_.blocks.size() || node.merge == node.block ||
                (merge_owner_[node.merge] != Cfg::NoBlock &&
                 merge_owner_[node.merge] != node.block) ||
                (IsLoopHeader(node.merge) && dominators_.Dominates(node.merge, node.block));
            if (shared) {
                return Fail("loop_header_selection",
                            "block " + std::to_string(node.block) +
                                " is a loop header with a shared selection merge at " +
                                std::to_string(node.merge));
            }
            merge_owner_[node.merge] = node.block;
            controls_[node.block].selection_merge = node.merge;
            // The loop split of this same header may already have allocated the label the
            // block's instructions move into; one label holds both constructs.
            if (controls_[node.block].loop_body_label.value == 0) {
                controls_[node.block].loop_body_label = module_.OpLabel();
                module_.Name(controls_[node.block].loop_body_label,
                             "loop_sel_" + std::to_string(node.block));
            }
        } else {
            if (!claim_merge(node.block, node.merge)) {
                return false;
            }
            controls_[node.block].selection_merge = node.merge;
        }
    }
    if (node.kind == NodeKind::Loop && node.header < controls_.size()) {
        if (!claim_merge(node.header, node.merge)) {
            return false;
        }
        LoopControl& loop = loops_[node.header];
        loop.header = node.header;
        loop.merge = node.merge;
        loop.continue_label = module_.OpLabel();
        module_.Name(loop.continue_label, "continue_" + std::to_string(node.header));
        continue_labels_[node.header] = loop.continue_label;
        controls_[node.header].loop_header = node.header;
        bool memory_guard = false;
        bool has_lane_region = false;
        const u32 ir = ir_of_cfg_[node.header];
        if (ir != Ir::NoBlock) {
            for (const auto& inst : program_.blocks[ir].insts) {
                if (((inst.op == Ir::Op::ImageStore || inst.op == Ir::Op::ImageAtomic ||
                      inst.op == Ir::Op::SharedStore) && inst.imm < program_.mem.size() &&
                     program_.mem[inst.imm].exec_arg != Ir::NoArg) ||
                    inst.op == Ir::Op::Demote) {
                    memory_guard = true;
                }
                if (inst.op == Ir::Op::LaneRegionBegin) {
                    has_lane_region = true;
                }
            }
        }
        // BB_V2_READY_PAGE_CACHE / BB_V2_READY_SRT_DIRECT: a cached or wide reader's check is
        // an inline if, so a read in a loop header would move this block's OpLoopMerge into the
        // if's merge block and leave the back edge pointing at the header label: not a loop
        // header any more. Give such a header its body label exactly as the rendezvous and
        // memory-guard loops take one.
        const bool ready_inline_read =
            ready_ != nullptr && ready_->ReadsRealData() &&
            (ready_->page_cache || ready_->srt_direct);
        if ((SplitComputeWave() || memory_guard || ready_inline_read || has_lane_region) &&
            controls_[node.header].loop_body_label.value == 0) {
            // Rendezvous loops and memory EXEC guards need their own merge. Keep them inside
            // the guest loop without moving its OpLoopMerge off the back-edge target. An If
            // at this header may have allocated the same body label already.
            controls_[node.header].loop_body_label = module_.OpLabel();
            module_.Name(controls_[node.header].loop_body_label,
                         "loop_wave_" + std::to_string(node.header));
        }
    }
    for (const Cfg::Node& child : node.children) {
        if (!CollectControl(child)) {
            return false;
        }
    }
    return true;
}

void Builder::EmitPhi(const Ir::Block& block, u32 phi_index, const Ir::Phi& phi) {
    phase_ = "phi";
    const u32 cfg_block = block.cfg_block;
    const bool loop_header = controls_[cfg_block].loop_header != Cfg::NoBlock;
    DeferredPhi record;
    record.ir_block = block.order;
    record.phi_index = phi_index;
    record.header = cfg_block;
    bool continue_added = false;
    std::vector<u32> split_added;
    const Cfg::Block& cfg = cfg_.blocks[cfg_block];
    for (const u32 pred : cfg.pred) {
        if (pred >= cfg_.blocks.size() || dominators_.reachable[pred] == 0 ||
            program_.block_of_cfg[pred] == Ir::NoBlock) {
            continue;
        }
        if (loop_header && dominators_.Dominates(cfg_block, pred)) {
            if (continue_added) {
                continue;
            }
            continue_added = true;
            record.keys.push_back(ContinueKey);
            record.parents.push_back(ContinueLabel(cfg_block));
            continue;
        }
        if (SplitRedirectHeader(pred, cfg_block) != Cfg::NoBlock) {
            continue;
        }
        record.keys.push_back(pred);
        record.parents.push_back(BlockExit(pred));
    }
    // A split block that branches here is a predecessor even when no CFG edge was redirected
    // to it; nested split blocks branch to the split of their enclosing construct instead.
    for (u32 header = 0; header < split_merges_.size(); ++header) {
        if (split_merges_[header].value == 0 || MergeOf(header) != cfg_block ||
            EnclosingSplit(header) != Cfg::NoBlock) {
            continue;
        }
        // A construct that joins at an enclosing loop header is a continue: its split block
        // branches to the loop's continue target, not to the header block itself, so it is not
        // a predecessor of this block and must not appear in its phis.
        if (IsLoopHeader(cfg_block) && dominators_.Dominates(cfg_block, header)) {
            continue;
        }
        split_added.push_back(header);
    }
    for (const u32 header : split_added) {
        record.keys.push_back(SplitKeyBase | header);
        record.parents.push_back(split_merges_[header]);
    }
    if (block.order == 0) {
        record.keys.push_back(EntryKey);
        record.parents.push_back(entry_label_);
    }
    if (record.keys.empty()) {
        Fail("phi_without_predecessor", "block " + std::to_string(cfg_block));
        return;
    }
    const Sirit::Id type = TypeOf(phi.type);
    const Sirit::Id id = module_.DeferredOpPhi(type, record.parents);
    module_.Name(id, "phi_" + std::to_string(block.order) + "_" + std::to_string(phi_index));
    SetValue(phi.result, id, type);
    deferred_.push_back(std::move(record));
}

void Builder::EmitPhis(const Ir::Block& block) {
    for (u32 i = 0; i < block.phis.size(); ++i) {
        EmitPhi(block, i, block.phis[i]);
    }
}

void Builder::EmitContinuePhis(u32 header, Sirit::Id label) {
    phase_ = "continue_phi";
    LoopControl& loop = loops_[header];
    std::vector<u32> backedges;
    for (const u32 pred : cfg_.blocks[header].pred) {
        if (pred < cfg_.blocks.size() && dominators_.reachable[pred] != 0 &&
            program_.block_of_cfg[pred] != Ir::NoBlock &&
            dominators_.Dominates(header, pred)) {
            backedges.push_back(pred);
        }
    }
    loop.backedges = backedges;
    const Ir::Block& block =
        program_.blocks[program_.block_of_cfg[header]];
    std::vector<Sirit::Id>& values = continue_values_[header];
    values.assign(block.phis.size(), {});
    for (u32 i = 0; i < block.phis.size(); ++i) {
        const Ir::Phi& phi = block.phis[i];
        if (backedges.empty()) {
            values[i] = Undef(TypeOf(phi.type));
            continue;
        }
        DeferredPhi record;
        record.in_continue = true;
        record.ir_block = block.order;
        record.phi_index = i;
        record.header = header;
        for (const u32 pred : backedges) {
            if (SplitRedirectHeader(pred, header) != Cfg::NoBlock) {
                continue; // represented by the split entry below
            }
            record.keys.push_back(pred);
            record.parents.push_back(BlockExit(pred));
        }
        // A construct that joins at this loop header has its split block on the way to the
        // continue target, so that split is a predecessor of the continue block; the values
        // it collected for the header's phis feed the continue phi.
        for (u32 candidate = 0; candidate < split_merges_.size(); ++candidate) {
            if (split_merges_[candidate].value == 0 || MergeOf(candidate) != header ||
                EnclosingSplit(candidate) != Cfg::NoBlock) {
                continue;
            }
            record.keys.push_back(SplitKeyBase | candidate);
            record.parents.push_back(split_merges_[candidate]);
        }
        const Sirit::Id type = TypeOf(phi.type);
        values[i] = module_.DeferredOpPhi(type, record.parents);
        module_.Name(values[i], "continue_phi_" + std::to_string(header) + "_" +
                                    std::to_string(i));
        deferred_.push_back(std::move(record));
    }
    (void)label;
}

void Builder::EmitContinueBlocks(u32 merge_cfg) {
    for (LoopControl& loop : loops_) {
        if (loop.header == Cfg::NoBlock || loop.emitted || loop.merge != merge_cfg) {
            continue;
        }
        loop.emitted = true;
        AddLabel(loop.continue_label);
        EmitContinuePhis(loop.header, loop.continue_label);
        module_.OpBranch(CfgLabel(loop.header));
    }
}

void Builder::EmitTerminator(const Ir::Block& block) {
    phase_ = "terminator";
    const u32 cfg_block = block.cfg_block;
    const Cfg::Block& cfg = cfg_.blocks[cfg_block];
    const bool loop_header = controls_[cfg_block].loop_header != Cfg::NoBlock;
    const bool split_loop = controls_[cfg_block].loop_body_label.value != 0;
    // The merge instruction must immediately precede the branch, so every lazily emitted
    // operand (entry-value loads, bitcasts) has to be materialized before it.
    const auto emit_merge = [&]() {
        if (split_loop) {
            // The loop merge is on the header block (EmitBlock); this one is the selection
            // header the split gave the block's own If. A one-target block needs no merge.
            if (cfg.succ.size() == 2 && controls_[cfg_block].selection_merge != Cfg::NoBlock &&
                controls_[cfg_block].selection_merge != MergeOf(cfg_block)) {
                module_.OpSelectionMerge(SelectionMergeLabel(cfg_block),
                                         spv::SelectionControlMask::MaskNone);
            }
        } else if (loop_header) {
            module_.OpLoopMerge(MergeLabel(cfg_block), ContinueLabel(cfg_block),
                                spv::LoopControlMask::MaskNone);
        } else if (cfg.succ.size() == 2) {
            module_.OpSelectionMerge(MergeLabel(cfg_block),
                                     spv::SelectionControlMask::MaskNone);
        }
    };
    if (cfg.succ.empty()) {
        emit_merge();
        // An ENDPGM block still has to leave the innermost selection construct through that
        // construct's split merge: a branch straight to the function exit bypasses a merge
        // declared for a shared exit, which is not a structured exit.
        module_.OpBranch(BranchTarget(cfg_block, Cfg::NoBlock));
        return;
    }
    if (cfg.succ.size() == 1) {
        if (cfg.succ[0].kind == Cfg::EdgeKind::Indirect) {
            Fail("indirect_branch", "block " + std::to_string(cfg_block));
            return;
        }
        emit_merge();
        module_.OpBranch(BranchTarget(cfg_block, cfg.succ[0].target));
        return;
    }
    if (cfg.succ.size() != 2) {
        Fail("too_many_successors", "block " + std::to_string(cfg_block));
        return;
    }
    if (!loop_header && controls_[cfg_block].selection_merge == Cfg::NoBlock) {
        Fail("branch_without_merge", "block " + std::to_string(cfg_block));
        return;
    }
    Sirit::Id condition = BranchCondition(block);
    if (failed_) {
        return;
    }
    emit_merge();
    module_.OpBranchConditional(condition, BranchTarget(cfg_block, cfg.succ[0].target),
                                BranchTarget(cfg_block, cfg.succ[1].target));
}

void Builder::PatchPhis() {
    phase_ = "patch";
    patch_cursor_ = 0;
    patch_arg_ = 0;
    module_.PatchDeferredPhi([this](std::size_t arg, Sirit::Id parent) {
        if (patch_cursor_ >= deferred_.size()) {
            return std::pair<Sirit::Id, Sirit::Id>{Undef(T(Basic::U32)), parent};
        }
        DeferredPhi& record = deferred_[patch_cursor_];
        if (patch_arg_ >= record.keys.size()) {
            ++patch_cursor_;
            patch_arg_ = 0;
            return std::pair<Sirit::Id, Sirit::Id>{Undef(T(Basic::U32)), parent};
        }
        const Ir::Block& block = program_.blocks[record.ir_block];
        const Ir::Phi& phi = block.phis[record.phi_index];
        const u32 key = record.keys[patch_arg_];
        Sirit::Id value{};
        if (key == EntryKey) {
            value = EntryValueOfVar(phi.var, phi.type);
        } else if (key == ContinueKey) {
            const auto it = continue_values_.find(record.header);
            if (it != continue_values_.end() && record.phi_index < it->second.size()) {
                value = it->second[record.phi_index];
            }
        } else if (key >= SplitKeyBase) {
            // The merge block's phi takes the value the split block collected for this phi.
            const auto it = split_values_.find(key - SplitKeyBase);
            if (it != split_values_.end() && record.phi_index < it->second.size()) {
                value = it->second[record.phi_index];
            }
        } else if (key < program_.Incoming(phi).size()) {
            value = Value(program_.Incoming(phi)[key]);
        }
        if (value.value == 0) {
            value = Undef(TypeOf(phi.type));
        }
        const Sirit::Id out_parent = record.parents[patch_arg_];
        ++patch_arg_;
        if (patch_arg_ >= record.keys.size()) {
            patch_arg_ = 0;
            ++patch_cursor_;
        }
        (void)arg;
        return std::pair<Sirit::Id, Sirit::Id>{value, out_parent};
    });
}

} // namespace GcnV2::Spirv
