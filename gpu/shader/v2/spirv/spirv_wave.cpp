// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

void Builder::CollectWaveMasks() {
    wave_masks_.assign(program_.values.size(), 0);
    for (u32 i = 0; i < program_.values.size(); ++i) {
        const auto& value = program_.Value(i);
        // VCC is also an ordinary scalar register pair. Only ballot-derived VCC values
        // are masks: treating a scalar VCC_HI loop counter as a mask pins it to zero.
        wave_masks_[i] = value.var == Ir::VariableId(Ir::VarKind::Exec, 0);
    }
    // Saved EXEC masks live in SGPRs and still feed SCC-based waterfall loops. Follow their
    // mask operations too; plain 64-bit addresses and counters must retain their full width.
    bool changed = true;
    while (changed) {
        changed = false;
        const auto mark = [&](u32 id, u8 role) {
            if (id < wave_masks_.size() && (wave_masks_[id] | role) != wave_masks_[id]) {
                wave_masks_[id] |= role; // 1: full64, 2: low32, 4: high32
                changed = true;
            }
        };
        const auto role = [&](u32 id) -> u8 { return id < wave_masks_.size() ? wave_masks_[id] : 0; };
        for (const auto& block : program_.blocks) {
            for (const auto& phi : block.phis) {
                for (const auto arg : program_.Incoming(phi)) mark(phi.result, role(arg));
            }
            for (const auto& inst : block.insts) {
                const auto args = program_.Args(inst);
                if (inst.op == Ir::Op::Ballot) mark(inst.result, 1);
                if (inst.op == Ir::Op::Lo32 || inst.op == Ir::Op::Hi32) {
                    if (!args.empty() && role(args[0]))
                        mark(inst.result, inst.op == Ir::Op::Lo32 ? 2 : 4);
                } else if (inst.op == Ir::Op::Make64) {
                    for (const auto arg : args) if (role(arg)) mark(inst.result, 1);
                } else if (inst.op == Ir::Op::Copy || inst.op == Ir::Op::Bitcast ||
                           inst.op == Ir::Op::And || inst.op == Ir::Op::Or || inst.op == Ir::Op::Xor ||
                           inst.op == Ir::Op::Not || inst.op == Ir::Op::QuadMask || inst.op == Ir::Op::Select) {
                    for (const auto arg : args) mark(inst.result, role(arg));
                }
            }
        }
    }
}

Sirit::Id Builder::LocalLinearId() {
    const auto x = ComputeBuiltin(spv::BuiltIn::LocalInvocationId, 0);
    const auto y = ComputeBuiltin(spv::BuiltIn::LocalInvocationId, 1);
    const auto z = ComputeBuiltin(spv::BuiltIn::LocalInvocationId, 2);
    return module_.OpIAdd(T(Basic::U32), x,
        module_.OpIMul(T(Basic::U32), ConstU32(compute_->num_thread[0]),
            module_.OpIAdd(T(Basic::U32), y,
                module_.OpIMul(T(Basic::U32), z, ConstU32(compute_->num_thread[1])))));
}

Sirit::Id Builder::WaveScratch() {
    if (wave_scratch_.value == 0) {
        const u32 threads = compute_->num_thread[0] * compute_->num_thread[1] * compute_->num_thread[2];
        const auto array = module_.TypeArray(T(Basic::U32), ConstU32((threads + 63) & ~63u));
        wave_scratch_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::Workgroup, array),
                                                 spv::StorageClass::Workgroup);
        module_.Name(wave_scratch_, "wave64_scratch");
    }
    return wave_scratch_;
}

Sirit::Id Builder::WaveLiveMask() {
    if (stage_ != Stage::Compute) {
        return live_mask_;
    }
    const u32 threads = compute_->num_thread[0] * compute_->num_thread[1] * compute_->num_thread[2];
    if (threads % 64 == 0) {
        return ConstU64(~u64{0});
    }
    const auto last = module_.OpUGreaterThanEqual(T(Basic::Bool), LocalLinearId(),
                                                 ConstU32(threads & ~63u));
    return module_.OpSelect(T(Basic::U64), last, ConstU64((u64{1} << (threads % 64)) - 1),
                             ConstU64(~u64{0}));
}

Sirit::Id Builder::WaveShuffle(Sirit::Id value, Sirit::Id lane) {
    // Callers prove wave-uniform control flow. Each invocation owns one ordinary LDS
    // word; no assumption about the driver's subgroup-to-LocalInvocationId mapping is needed.
    const auto linear = LocalLinearId();
    const auto base = module_.OpBitwiseAnd(T(Basic::U32), linear, ConstU32(~63u));
    const auto pointer_type = Ptr(spv::StorageClass::Workgroup, T(Basic::U32));
    const auto scratch = WaveScratch();
    module_.OpStore(module_.OpAccessChain(pointer_type, scratch, linear), value);
    WaveRendezvous();
    const auto index = module_.OpIAdd(T(Basic::U32), base, lane);
    const u32 threads = compute_->num_thread[0] * compute_->num_thread[1] * compute_->num_thread[2];
    const auto present = module_.OpULessThan(T(Basic::Bool), index, ConstU32(threads));
    // An absent source is undefined on GCN. Still avoid an uninitialised/OOB LDS read.
    const auto safe = module_.OpSelect(T(Basic::U32), present, index, linear);
    const auto result = module_.OpLoad(T(Basic::U32),
                                       module_.OpAccessChain(pointer_type, scratch, safe));
    WaveRendezvous(); // every reader finishes before the next exchange reuses the words
    return NoteType(module_.OpSelect(T(Basic::U32), present, result, ConstU32(0)), T(Basic::U32));
}

Sirit::Id Builder::WaveBallot(Sirit::Id predicate) {
    u64 bits = 0;
    u32 width = 0;
    if (ConstantOf(predicate, bits, width)) {
        return bits != 0 ? WaveLiveMask() : ConstU64(0);
    }
    const auto linear = LocalLinearId();
    const auto lane = module_.OpBitwiseAnd(T(Basic::U32), linear, ConstU32(63));
    const auto base = module_.OpBitwiseAnd(T(Basic::U32), linear, ConstU32(~63u));
    const auto scratch = WaveScratch();
    const auto pointer_type = Ptr(spv::StorageClass::Workgroup, T(Basic::U32));
    const auto lo_ptr = module_.OpAccessChain(pointer_type, scratch, base);
    const auto hi_ptr = module_.OpAccessChain(pointer_type, scratch,
                                             module_.OpIAdd(T(Basic::U32), base, ConstU32(1)));
    // Atomic resets may overlap, but all write zero and finish before the reduction. This
    // keeps the barrier out of lane-divergent control, including partial workgroups.
    module_.OpAtomicExchange(T(Basic::U32), lo_ptr, ConstU32(u32(spv::Scope::Workgroup)),
                        ConstU32(0), ConstU32(0));
    module_.OpAtomicExchange(T(Basic::U32), hi_ptr, ConstU32(u32(spv::Scope::Workgroup)),
                        ConstU32(0), ConstU32(0));
    WaveRendezvous();
    const auto half = module_.OpShiftRightLogical(T(Basic::U32), lane, ConstU32(5));
    const auto ptr = module_.OpAccessChain(pointer_type, scratch,
                                          module_.OpIAdd(T(Basic::U32), base, half));
    const auto bit = module_.OpShiftLeftLogical(T(Basic::U32), ConstU32(1),
                                               module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(31)));
    const auto active = module_.OpSelect(T(Basic::U32), predicate, bit, ConstU32(0));
    module_.OpAtomicOr(T(Basic::U32), ptr, ConstU32(u32(spv::Scope::Workgroup)), ConstU32(0), active);
    WaveRendezvous();
    const auto low = module_.OpUConvert(T(Basic::U64), module_.OpLoad(T(Basic::U32), lo_ptr));
    const auto high = module_.OpShiftLeftLogical(T(Basic::U64),
        module_.OpUConvert(T(Basic::U64), module_.OpLoad(T(Basic::U32), hi_ptr)), ConstU32(32));
    const auto result = module_.OpBitwiseOr(T(Basic::U64), low, high);
    WaveRendezvous();
    return result;
}

} // namespace GcnV2::Spirv
