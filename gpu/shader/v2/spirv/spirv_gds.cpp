// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 7: GDS append/consume. The counter is a dword in the GDS storage
// buffer at M0[31:16] + the instruction offset. GCN increments it once per wave by the number
// of active lanes and returns the same previous value to every lane; the shader turns that into
// per-lane indices with V_MBCNT, which is already part of the program. A SPIR-V invocation
// cannot do a wave-wide atomic directly, so every invocation takes part in a subgroup ballot,
// one lane carries the active-lane count into the atomic (the others add zero), and the old
// value is shuffled back from that lane to the subgroup.
#include <string_view>

#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

namespace {

constexpr u32 SubgroupScope = 3; // SPIR-V Scope::Subgroup

const std::string_view MemName(const Ir::Program& program, const Ir::MemInfo& mem) {
    return mem.name < program.mem_names.size() ? program.mem_names[mem.name]
                                               : std::string_view("?");
}

} // namespace

bool Builder::EmitDataAppend(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    return EmitDataShareCounter(inst, mem, true);
}

bool Builder::EmitDataConsume(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    return EmitDataShareCounter(inst, mem, false);
}

bool Builder::EmitDataShareCounter(const Ir::Inst& inst, const Ir::MemInfo& mem, bool append) {
    const std::string_view name = MemName(program_, mem);
    if (name == "DS_ORDERED_COUNT") {
        // Its ordering is stronger than a plain counter update; refusing beats a silent loss.
        return Fail("gds_counter", "DS_ORDERED_COUNT");
    }
    if (subgroup_size_ != 32 && subgroup_size_ != 64) {
        // A different physical size needs an explicit logical-wave implementation.
        return Fail("wave_size", std::string(name));
    }
    const auto args = program_.Args(inst);
    if (mem.address_arg == Ir::NoArg || mem.address_arg >= args.size() ||
        mem.exec_arg == Ir::NoArg || mem.exec_arg >= args.size()) {
        return Fail("gds_counter", std::string(name) + " missing address or EXEC");
    }
    if (inst.imm >= plan_.node_slots.size()) {
        return Fail("gds_counter", std::string(name) + " without a plan node");
    }
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot == Plan::NoSlot || slot >= plan_.resources.size() ||
        plan_.resources[slot].kind != Plan::ResourceKind::Gds) {
        return Fail("gds_counter", std::string(name) + " without a GDS slot");
    }
    const Sirit::Id buffer = BufferVar(slot);
    if (buffer.value == 0) {
        return Fail("dynamic_resource", std::string(name));
    }

    // The GDS counter address is M0[31:16] plus the DS immediate. Both are byte quantities;
    // shifting the sum right by two yields the dword index in the GDS buffer. Unlike every
    // other DS access, append/consume do not read VADDR.
    const Sirit::Id m0 = AsU32(Value(args[mem.address_arg]));
    const Sirit::Id base =
        module_.OpBitFieldUExtract(T(Basic::U32), m0, ConstU32(16), ConstU32(16));
    const Sirit::Id byte_address =
        module_.OpIAdd(T(Basic::U32), base, ConstU32(mem.ds_offset));
    const Sirit::Id index =
        module_.OpShiftRightLogical(T(Basic::U32), byte_address, ConstU32(2));
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);

    module_.AddCapability(spv::Capability::GroupNonUniform);
    module_.AddCapability(spv::Capability::GroupNonUniformBallot);
    const Sirit::Id scope = ConstU32(SubgroupScope);
    const Sirit::Id lane = SubgroupLane();

    // The active-lane mask is EXEC at this point. It masks out lanes that the game disabled,
    // and the ballot additionally drops invocations the hardware does not run (a workgroup
    // smaller than one subgroup).
    const Sirit::Id exec = AsU64(Value(args[mem.exec_arg]));
    const Sirit::Id shift = module_.OpUConvert(T(Basic::U64), lane);
    const Sirit::Id bit =
        module_.OpBitwiseAnd(T(Basic::U64),
                             module_.OpShiftRightLogical(T(Basic::U64), exec, shift),
                             ConstU64(1));
    const Sirit::Id active = module_.OpINotEqual(
        T(Basic::Bool), module_.OpUConvert(T(Basic::U32), bit), ConstU32(0));
    Sirit::Id count{};
    if (SplitComputeWave()) {
        const auto mask = BallotMask(active);
        const auto low = module_.OpUConvert(T(Basic::U32), mask);
        const auto high = module_.OpUConvert(T(Basic::U32),
            module_.OpShiftRightLogical(T(Basic::U64), mask, ConstU32(32)));
        count = module_.OpIAdd(T(Basic::U32), module_.OpBitCount(T(Basic::U32), low),
                                module_.OpBitCount(T(Basic::U32), high));
    } else {
    const Sirit::Id ballot = module_.OpGroupNonUniformBallot(Vec(T(Basic::U32), 4), scope,
                                                              active);
    count = module_.OpGroupNonUniformBallotBitCount(
        T(Basic::U32), scope, spv::GroupOperation::Reduce, ballot);
    }

    // Exactly one lane adds the wave's active count. The others add/subtract zero, which does
    // not change the counter; their old values are discarded by the shuffle. Lane 0 is used
    // rather than the lowest active lane: it always exists and executes this code, while
    // BallotFindLSB is undefined for an empty ballot (EXEC=0, where GCN would not run the
    // instruction at all and the zero update leaves the counter untouched).
    Sirit::Id leader = ConstU32(0);
    if (subgroup_size_ == 32 && stage_ != Stage::Compute) {
        // Graphics subgroups may be partially populated. Their first participating lane,
        // rather than ID 0, must perform the update. Fragment helper election is refused.
        leader = module_.OpFindILsb(T(Basic::U32),
            module_.OpUConvert(T(Basic::U32), BallotMask(ConstBool(true))));
    }
    const Sirit::Id elected = module_.OpIEqual(T(Basic::Bool), lane, leader);
    const Sirit::Id amount =
        module_.OpSelect(T(Basic::U32), elected, count, ConstU32(0));
    const Sirit::Id scope_device = ConstU32(u32(spv::Scope::Device));
    const Sirit::Id semantics = ConstU32(0); // relaxed, as the rest of the GCN atomics
    const Sirit::Id old =
        append ? module_.OpAtomicIAdd(T(Basic::U32), pointer, scope_device, semantics, amount)
               : module_.OpAtomicISub(T(Basic::U32), pointer, scope_device, semantics, amount);

    // Every lane receives the counter value from before the wave's update, exactly what GCN
    // returns. The following V_MBCNT instructions add the lane's position inside EXEC.
    // OpGroupNonUniformBroadcast would be the direct fit, but before SPIR-V 1.5 its value
    // operand must be a constant; Shuffle from lane 0 (the lane that added the count) has the
    // same result here and is defined even when the ballot is empty.
    module_.AddCapability(spv::Capability::GroupNonUniformShuffle);
    const Sirit::Id value =
        SplitComputeWave() ? WaveShuffle(old, ConstU32(0))
            : module_.OpGroupNonUniformShuffle(T(Basic::U32), scope, old, leader);
    const std::vector<u32> results = MemResults(inst.imm);
    if (!results.empty() && results[0] != Ir::NoValue) {
        SetValue(results[0], value, T(Basic::U32));
    }
    return true;
}

} // namespace GcnV2::Spirv
