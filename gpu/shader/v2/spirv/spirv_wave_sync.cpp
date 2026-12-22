// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

void Builder::InitWaveSync() {
    const u32 threads = compute_->num_thread[0] * compute_->num_thread[1] * compute_->num_thread[2];
    if (threads <= 32) return;
    const auto array = module_.TypeArray(T(Basic::U32), ConstU32((threads + 63) / 64));
    wave_counters_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::Workgroup, array),
                                              spv::StorageClass::Workgroup);
    module_.Name(wave_counters_, "wave64_phases");
    wave_phase_ = module_.AddLocalVariable(Ptr(spv::StorageClass::Function, T(Basic::U32)),
                                          spv::StorageClass::Function, ConstU32(0));
    module_.Name(wave_phase_, "wave64_phase");
    const auto linear = LocalLinearId();
    const auto wave = module_.OpShiftRightLogical(T(Basic::U32), linear, ConstU32(6));
    const auto lane = module_.OpBitwiseAnd(T(Basic::U32), linear, ConstU32(63));
    const auto pointer = module_.OpAccessChain(Ptr(spv::StorageClass::Workgroup, T(Basic::U32)),
                                              wave_counters_, wave);
    const auto init = module_.OpLabel();
    const auto done = module_.OpLabel();
    const auto leader = module_.OpIEqual(T(Basic::Bool), lane, ConstU32(0));
    module_.OpSelectionMerge(done, spv::SelectionControlMask::MaskNone);
    module_.OpBranchConditional(leader, init, done);
    AddLabel(init);
    module_.OpStore(pointer, ConstU32(0));
    module_.OpBranch(done);
    AddLabel(done);
    // This is before the guest CFG: all invocations initialise their wave's counter once.
    (void)EmitBarrier();
}

void Builder::WaveRendezvous() {
    const u32 threads = compute_->num_thread[0] * compute_->num_thread[1] * compute_->num_thread[2];
    const auto scope = ConstU32(u32(spv::Scope::Workgroup));
    const auto acq_rel = ConstU32(u32(spv::MemorySemanticsMask::AcquireRelease) |
                                   u32(spv::MemorySemanticsMask::WorkgroupMemory));
    const auto single = [&] {
        module_.AddCapability(spv::Capability::GroupNonUniform);
        module_.OpControlBarrier(ConstU32(u32(spv::Scope::Subgroup)), scope, acq_rel);
    };
    if (threads <= 32) {
        single();
        return;
    }
    const auto linear = LocalLinearId();
    const auto wave = module_.OpShiftRightLogical(T(Basic::U32), linear, ConstU32(6));
    const auto pointer = module_.OpAccessChain(Ptr(spv::StorageClass::Workgroup, T(Basic::U32)),
                                              wave_counters_, wave);
    auto participants = ConstU32(64);
    if (threads % 64 != 0) {
        const auto last = module_.OpIEqual(T(Basic::Bool), wave, ConstU32(threads / 64));
        participants = module_.OpSelect(T(Basic::U32), last, ConstU32(threads % 64), participants);
    }
    Sirit::Id join{};
    if (threads % 64 != 0 && threads % 64 <= 32) {
        const auto one = module_.OpLabel();
        const auto pair = module_.OpLabel();
        join = module_.OpLabel();
        const auto one_subgroup = module_.OpULessThanEqual(T(Basic::Bool), participants, ConstU32(32));
        module_.OpSelectionMerge(join, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(one_subgroup, one, pair);
        AddLabel(one);
        single();
        module_.OpBranch(join);
        AddLabel(pair);
    }
    // Count invocations rather than elected subgroup leaders: the logical wave is defined by
    // linear LocalInvocationId, independent of the driver's subgroup lane numbering. Only
    // this logical wave touches this counter; different waves may execute different CFG arms.
    const auto phase = module_.OpIAdd(T(Basic::U32), module_.OpLoad(T(Basic::U32), wave_phase_), participants);
    module_.OpStore(wave_phase_, phase);
    module_.OpAtomicIAdd(T(Basic::U32), pointer, scope, acq_rel, ConstU32(1));
    const auto header = module_.OpLabel();
    const auto poll = module_.OpLabel();
    const auto next = module_.OpLabel();
    const auto done = module_.OpLabel();
    module_.OpBranch(header);
    AddLabel(header);
    module_.OpLoopMerge(done, next, spv::LoopControlMask::MaskNone);
    module_.OpBranch(poll);
    AddLabel(poll);
    const auto count = module_.OpAtomicLoad(T(Basic::U32), pointer, scope,
        ConstU32(u32(spv::MemorySemanticsMask::Acquire) | u32(spv::MemorySemanticsMask::WorkgroupMemory)));
    // Faster lanes can enter the next phase, but cannot finish it without this invocation.
    // The lead is at most 63; a modular comparison also handles 32-bit counter wrap without ABA.
    const auto delta = module_.OpISub(T(Basic::U32), count, phase);
    const auto reached = module_.OpIEqual(T(Basic::Bool),
        module_.OpBitwiseAnd(T(Basic::U32), delta, ConstU32(0x80000000u)), ConstU32(0));
    module_.OpBranchConditional(reached, done, next);
    AddLabel(next);
    module_.OpBranch(header);
    AddLabel(done);
    if (join.value != 0) {
        module_.OpBranch(join);
        AddLabel(join);
    } else {
        join = done;
    }
    block_exit_labels_[current_block_] = join;
}

} // namespace GcnV2::Spirv
