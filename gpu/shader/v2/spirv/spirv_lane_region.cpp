// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, BB_V2_LANE_REGIONS: a lane region is a structured if on the lane's EXEC
// bit. The instructions between LaneRegionBegin and LaneRegionEnd run in the active lanes only;
// the LaneSelects flagged FlagRegionMerge right after the end become OpPhi of the value the
// region left and the value before it. The driver masks the lanes itself (on AMD: EXEC) instead
// of one select per written register.

#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::CurrentLabel() const {
    if (current_block_ < block_exit_labels_.size() && block_exit_labels_[current_block_].value != 0) {
        return block_exit_labels_[current_block_];
    }
    return block_labels_[current_block_];
}

bool Builder::EmitLaneRegion(const Ir::Inst& inst) {
    if (!LaneRegionsEmitted()) {
        return true; // the flagged merges stay selects there
    }
    if (inst.op == Ir::Op::LaneRegionBegin) {
        const auto args = program_.Args(inst);
        if (args.empty()) {
            return Fail("lane_region", "no mask");
        }
        const Sirit::Id mask = AsU64(Value(args[0]));
        const Sirit::Id lane = module_.OpUConvert(T(Basic::U64), SubgroupLane());
        const Sirit::Id bit = module_.OpBitwiseAnd(
            T(Basic::U64), module_.OpShiftRightLogical(T(Basic::U64), mask, lane), ConstU64(1));
        const Sirit::Id active = module_.OpINotEqual(T(Basic::Bool), bit, ConstU64(0));
        region_header_ = CurrentLabel();
        region_merge_ = module_.OpLabel();
        const Sirit::Id body = module_.OpLabel();
        module_.OpSelectionMerge(region_merge_, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(active, body, region_merge_);
        AddLabel(body);
        block_exit_labels_[current_block_] = body;
        return true;
    }
    // LaneRegionEnd: the body's last label is the merges' first predecessor.
    region_tail_ = CurrentLabel();
    module_.OpBranch(region_merge_);
    AddLabel(region_merge_);
    block_exit_labels_[current_block_] = region_merge_;
    return true;
}

} // namespace GcnV2::Spirv
