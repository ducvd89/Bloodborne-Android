// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: SSA ALU -> SPIR-V. Subgroup-uniform values are ordinary SSA
// values (no broadcast is inserted); per-lane values are plain SPIR-V scalars. Lane operations
// use the subgroup group instructions, and the GCN 64-lane ballot is two words of the 128-bit
// OpGroupNonUniformBallot result.
#include <bit>
#include <cmath>

#include "shader/v2/spirv/spirv_builder.h"

#include <spirv/unified1/GLSL.std.450.h>

namespace GcnV2::Spirv {

namespace {

bool IsLogical(Ir::Type type) {
    return type == Ir::Type::U1;
}

} // namespace

bool Builder::AluSupported(Ir::Op op) const {
    switch (op) {
    case Ir::Op::Undef:
    case Ir::Op::Const:
    case Ir::Op::Copy:
    case Ir::Op::Bitcast:
    case Ir::Op::Make64:
    case Ir::Op::Lo32:
    case Ir::Op::Hi32:
    case Ir::Op::ZeroExtend:
    case Ir::Op::SignExtend:
    case Ir::Op::IAdd:
    case Ir::Op::ISub:
    case Ir::Op::IMul:
    case Ir::Op::IMulHi:
    case Ir::Op::IMin:
    case Ir::Op::IMax:
    case Ir::Op::IAbs:
    case Ir::Op::INeg:
    case Ir::Op::FAdd:
    case Ir::Op::FSub:
    case Ir::Op::FMul:
    case Ir::Op::FFma:
    case Ir::Op::FMin:
    case Ir::Op::FMax:
    case Ir::Op::FMin3:
    case Ir::Op::FMax3:
    case Ir::Op::FMed3:
    case Ir::Op::FNeg:
    case Ir::Op::FAbs:
    case Ir::Op::FFloor:
    case Ir::Op::FCeil:
    case Ir::Op::FTrunc:
    case Ir::Op::FRndNe:
    case Ir::Op::FFract:
    case Ir::Op::FExp2:
    case Ir::Op::FLog2:
    case Ir::Op::FRcp:
    case Ir::Op::FRsqrt:
    case Ir::Op::FSqrt:
    case Ir::Op::FSin:
    case Ir::Op::FCos:
    case Ir::Op::FLdexp:
    case Ir::Op::FConvert:
    case Ir::Op::FIsNan:
    case Ir::Op::FIsInf:
    case Ir::Op::FPClass:
    case Ir::Op::FCmp:
    case Ir::Op::ICmp:
    case Ir::Op::And:
    case Ir::Op::Or:
    case Ir::Op::Xor:
    case Ir::Op::Not:
    case Ir::Op::Shl:
    case Ir::Op::ShrL:
    case Ir::Op::ShrA:
    case Ir::Op::BitReverse:
    case Ir::Op::BitCount:
    case Ir::Op::FindLsb:
    case Ir::Op::FindMsb:
    case Ir::Op::FindSMsb:
    case Ir::Op::Bfe:
    case Ir::Op::Bfi:
    case Ir::Op::Bfm:
    case Ir::Op::AlignBit:
    case Ir::Op::AlignByte:
    case Ir::Op::SadU32:
    case Ir::Op::Select:
    case Ir::Op::LaneSelect:
    case Ir::Op::LaneMask:
    case Ir::Op::Ballot:
    case Ir::Op::QuadMask:
    case Ir::Op::Mbcnt:
    case Ir::Op::ReadLane:
    case Ir::Op::ReadFirstLane:
    case Ir::Op::WriteLane:
    case Ir::Op::CvtFToI:
    case Ir::Op::CvtFToU:
    case Ir::Op::CvtIToF:
    case Ir::Op::CvtUToF:
    case Ir::Op::F32ToF16:
    case Ir::Op::F16ToF32:
    case Ir::Op::Pack2xF16:
    case Ir::Op::UnpackF16:
    case Ir::Op::PackNormU16:
    case Ir::Op::PackNormI16:
    case Ir::Op::PackU16:
    case Ir::Op::PackI16:
    case Ir::Op::PackU8:
        return true;
    default:
        return false;
    }
}

Sirit::Id Builder::BallotMask(Sirit::Id predicate) {
    if (SplitComputeWave()) return WaveBallot(predicate);
    module_.AddCapability(spv::Capability::GroupNonUniformBallot);
    module_.AddCapability(spv::Capability::GroupNonUniform);
    const Sirit::Id ballot = module_.OpGroupNonUniformBallot(Vec(T(Basic::U32), 4),
                                                              ConstU32(3), predicate);
    const Sirit::Id low = module_.OpCompositeExtract(T(Basic::U32), ballot, 0u);
    const Sirit::Id high = subgroup_size_ == 32 ? ConstU32(0)
        : module_.OpCompositeExtract(T(Basic::U32), ballot, 1u);
    const Sirit::Id high64 = module_.OpShiftLeftLogical(
        T(Basic::U64), module_.OpUConvert(T(Basic::U64), high), ConstU32(32));
    return module_.OpBitwiseOr(T(Basic::U64), module_.OpUConvert(T(Basic::U64), low), high64);
}

Sirit::Id Builder::LaneBitTest(Sirit::Id low, Sirit::Id high) {
    // A 64-lane mask's bit for the current lane, without any 64-bit ALU: pick the half by
    // lane bit 5 and shift the u32 half by lane & 31. Wave32 only ever reads the low half.
    const Sirit::Id lane = SubgroupLane();
    const Sirit::Id index = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(31));
    Sirit::Id half = low;
    u64 low_bits = 0;
    u64 high_bits = 0;
    u32 low_width = 0;
    u32 high_width = 0;
    const bool same = low.value == high.value ||
                      (ConstantOf(low, low_bits, low_width) &&
                       ConstantOf(high, high_bits, high_width) &&
                       low_width == high_width && low_bits == high_bits);
    if (!same) {
        const Sirit::Id upper = module_.OpINotEqual(
            T(Basic::Bool), module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(32)),
            ConstU32(0));
        half = module_.OpSelect(T(Basic::U32), upper, high, low);
    }
    const Sirit::Id bit = module_.OpBitwiseAnd(
        T(Basic::U32), module_.OpShiftRightLogical(T(Basic::U32), half, index), ConstU32(1));
    return NoteType(module_.OpINotEqual(T(Basic::Bool), bit, ConstU32(0)), T(Basic::Bool));
}

Sirit::Id Builder::LaneBit(u32 mask_value) {
    if (const auto it = lane_bits_.find(mask_value);
        it != lane_bits_.end() && it->second.first == label_epoch_) {
        return it->second.second;
    }
    const Sirit::Id mask = Value(mask_value);
    Sirit::Id condition{};
    u64 bits = 0;
    u32 width = 0;
    const bool wide = mask_value != Ir::NoValue && mask_value < program_.values.size() &&
                      program_.Value(mask_value).type == Ir::Type::B64;
    if (ConstantOf(mask, bits, width) && width == 64) {
        if (bits == 0) {
            condition = ConstBool(false);
        } else if (bits == ~u64{0}) {
            condition = ConstBool(true);
        } else {
            condition = LaneBitTest(ConstU32(u32(bits)), ConstU32(u32(bits >> 32)));
        }
    } else if (!state_machine_ && mask.value != 0) {
        const auto halves = value64_halves_.find(mask.value);
        if (halves != value64_halves_.end()) {
            condition = LaneBitTest(halves->second.first, halves->second.second);
        }
    }
    if (condition.value == 0 && wide) {
        // Truncation, not a bitcast: the two halves of the 64-lane mask.
        const Sirit::Id mask64 = AsU64(mask);
        const Sirit::Id low = NoteType(module_.OpUConvert(T(Basic::U32), mask64), T(Basic::U32));
        const Sirit::Id high = NoteType(
            module_.OpUConvert(
                T(Basic::U32),
                module_.OpShiftRightLogical(T(Basic::U64), mask64, ConstU32(32))),
            T(Basic::U32));
        condition = LaneBitTest(low, high);
    }
    if (condition.value == 0) {
        // A 32-bit mask (the IR does not produce one today): lanes above 31 are inactive.
        const Sirit::Id lane = SubgroupLane();
        const Sirit::Id index = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(31));
        const Sirit::Id bit = module_.OpBitwiseAnd(
            T(Basic::U32),
            module_.OpShiftRightLogical(T(Basic::U32), AsU32(mask), index), ConstU32(1));
        condition = NoteType(
            module_.OpLogicalAnd(
                T(Basic::Bool),
                module_.OpULessThan(T(Basic::Bool), lane, ConstU32(32)),
                module_.OpINotEqual(T(Basic::Bool), bit, ConstU32(0))),
            T(Basic::Bool));
    }
    lane_bits_[mask_value] = {label_epoch_, condition};
    return condition;
}

Sirit::Id Builder::FoldAluConst(Ir::Op op, Sirit::Id type, Sirit::Id left, Sirit::Id right) {
    u64 a = 0;
    u64 b = 0;
    u32 aw = 0;
    u32 bw = 0;
    const u32 width = BasicWidth(type);
    if (width == 0 || !ConstantOf(left, a, aw) || !ConstantOf(right, b, bw) || aw != width ||
        bw != width) {
        return {};
    }
    const u64 mask = width == 64 ? ~u64{0} : (u64{1} << width) - 1;
    u64 result = 0;
    switch (op) {
    case Ir::Op::IAdd: result = a + b; break;
    case Ir::Op::ISub: result = a - b; break;
    case Ir::Op::IMul: result = a * b; break;
    case Ir::Op::And: result = a & b; break;
    case Ir::Op::Or: result = a | b; break;
    case Ir::Op::Xor: result = a ^ b; break;
    default: return {};
    }
    return ConstInt(type, result & mask);
}

bool Builder::EmitAlu(const Ir::Block& block, const Ir::Inst& inst) {
    (void)block;
    phase_ = "alu";
    const Sirit::Id type = TypeOf(inst.type);
    const auto args = program_.Args(inst);
    switch (inst.op) {
    case Ir::Op::Nop:
        return true;
    case Ir::Op::Undef:
    case Ir::Op::Const:
    case Ir::Op::Copy:
    case Ir::Op::Bitcast:
    case Ir::Op::Make64:
    case Ir::Op::Lo32:
    case Ir::Op::Hi32:
    case Ir::Op::ZeroExtend:
    case Ir::Op::SignExtend:
    case Ir::Op::IAdd:
    case Ir::Op::ISub:
    case Ir::Op::IMul:
    case Ir::Op::IMulHi:
    case Ir::Op::IMin:
    case Ir::Op::IMax:
    case Ir::Op::IAbs:
    case Ir::Op::INeg:
        return EmitAluInt(inst, args, type);
    case Ir::Op::FAdd:
    case Ir::Op::FSub:
    case Ir::Op::FMul:
    case Ir::Op::FFma:
    case Ir::Op::FMin:
    case Ir::Op::FMax:
    case Ir::Op::FMin3:
    case Ir::Op::FMax3:
    case Ir::Op::FMed3:
    case Ir::Op::FNeg:
    case Ir::Op::FAbs:
    case Ir::Op::FFloor:
    case Ir::Op::FCeil:
    case Ir::Op::FTrunc:
    case Ir::Op::FRndNe:
    case Ir::Op::FFract:
    case Ir::Op::FExp2:
    case Ir::Op::FLog2:
    case Ir::Op::FRcp:
    case Ir::Op::FRsqrt:
    case Ir::Op::FSqrt:
    case Ir::Op::FSin:
    case Ir::Op::FCos:
    case Ir::Op::FLdexp:
    case Ir::Op::FConvert:
    case Ir::Op::FIsNan:
    case Ir::Op::FIsInf:
    case Ir::Op::FPClass:
        return EmitAluFloat(inst, args, type);
    case Ir::Op::FCmp:
    case Ir::Op::ICmp:
        return EmitAluCompare(inst, args, type);
    case Ir::Op::And:
    case Ir::Op::Or:
    case Ir::Op::Xor:
    case Ir::Op::Not:
    case Ir::Op::Shl:
    case Ir::Op::ShrL:
    case Ir::Op::ShrA:
    case Ir::Op::BitReverse:
    case Ir::Op::BitCount:
    case Ir::Op::FindLsb:
    case Ir::Op::FindMsb:
    case Ir::Op::FindSMsb:
    case Ir::Op::Bfe:
    case Ir::Op::Bfi:
    case Ir::Op::Bfm:
    case Ir::Op::AlignBit:
    case Ir::Op::AlignByte:
    case Ir::Op::SadU32:
        return EmitAluBit(inst, args, type);
    case Ir::Op::Select:
    case Ir::Op::LaneSelect:
    case Ir::Op::LaneMask:
    case Ir::Op::Ballot:
    case Ir::Op::QuadMask:
    case Ir::Op::Mbcnt:
    case Ir::Op::ReadLane:
    case Ir::Op::ReadFirstLane:
    case Ir::Op::WriteLane:
        return EmitAluLane(inst, args, type);
    case Ir::Op::CvtFToI:
    case Ir::Op::CvtFToU:
    case Ir::Op::CvtIToF:
    case Ir::Op::CvtUToF:
    case Ir::Op::F32ToF16:
    case Ir::Op::F16ToF32:
    case Ir::Op::Pack2xF16:
    case Ir::Op::UnpackF16:
    case Ir::Op::PackNormU16:
    case Ir::Op::PackNormI16:
    case Ir::Op::PackU16:
    case Ir::Op::PackI16:
    case Ir::Op::PackU8:
        return EmitAluConvert(inst, args, type);
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluInt(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    switch (inst.op) {
    case Ir::Op::Undef:
        return set(Undef(type));
    case Ir::Op::Const:
        return set(ConstInt(type, inst.imm));
    case Ir::Op::Copy: {
        if (!need(1)) return false;
        // A copy to a register keeps the source's natural type: the value's SPIR-V id is the
        // same, and recording the IR's bit type instead would make the next float use emit a
        // bitcast to the type it already has.
        const Sirit::Id src = arg(0);
        const Sirit::Id spv_type = SpvTypeOf(src);
        SetValue(inst.result, src, spv_type.value != 0 ? spv_type : type);
        return true;
    }
    case Ir::Op::Bitcast:
        if (!need(1)) return false;
        return set(As(arg(0), type));
    case Ir::Op::Make64: {
        if (!need(2)) return false;
        u64 low_bits = 0;
        u64 high_bits = 0;
        u32 low_width = 0;
        u32 high_width = 0;
        if (ConstantOf(arg(0), low_bits, low_width) &&
            ConstantOf(arg(1), high_bits, high_width) && low_width == 32 &&
            high_width == 32) {
            return set(ConstU64((high_bits << 32) | (low_bits & 0xffffffffull)));
        }
        const Sirit::Id low = AsU32(arg(0));
        const Sirit::Id high = AsU32(arg(1));
        const Sirit::Id low64 = module_.OpUConvert(T(Basic::U64), low);
        const Sirit::Id high64 = module_.OpShiftLeftLogical(
            T(Basic::U64), module_.OpUConvert(T(Basic::U64), high), ConstU32(32));
        const Sirit::Id result = module_.OpBitwiseOr(T(Basic::U64), low64, high64);
        if (!state_machine_) {
            // The mask's two words are already SSA values: a lane test or a VCC read can use
            // them without converting the packed u64 back.
            value64_halves_[result.value] = {low, high};
        }
        return set(result);
    }
    case Ir::Op::Lo32: {
        if (!need(1)) return false;
        u64 bits = 0;
        u32 width = 0;
        if (ConstantOf(arg(0), bits, width) && width == 64) {
            return set(ConstU32(u32(bits)));
        }
        return set(module_.OpUConvert(T(Basic::U32), AsU64(arg(0))));
    }
    case Ir::Op::Hi32: {
        if (!need(1)) return false;
        u64 bits = 0;
        u32 width = 0;
        if (ConstantOf(arg(0), bits, width) && width == 64) {
            return set(ConstU32(u32(bits >> 32)));
        }
        return set(module_.OpUConvert(
            T(Basic::U32),
            module_.OpShiftRightLogical(T(Basic::U64), AsU64(arg(0)), ConstU32(32))));
    }
    case Ir::Op::ZeroExtend:
    case Ir::Op::SignExtend: {
        if (!need(1)) return false;
        if (IsLogical(inst.type)) {
            return set(U32ToBool(arg(0)));
        }
        u64 extend_bits = 0;
        u32 extend_width = 0;
        if (ConstantOf(arg(0), extend_bits, extend_width)) {
            if (inst.type == Ir::Type::B64 && extend_width == 32) {
                const u64 value = inst.op == Ir::Op::SignExtend
                                      ? u64(s64(s32(u32(extend_bits))))
                                      : (extend_bits & 0xffffffffull);
                return set(ConstU64(value));
            }
            if (inst.type == Ir::Type::B32 && extend_width == 32) {
                // The source may be a float constant (a natural-type register); the result is a
                // B32 value, so reinterpret rather than record the float id as B32.
                return set(As(arg(0), type));
            }
        }
        if (inst.type == Ir::Type::B64) {
            const Sirit::Id value =
                inst.op == Ir::Op::SignExtend ? module_.OpSConvert(T(Basic::U64), AsI32(arg(0)))
                                              : module_.OpUConvert(T(Basic::U64), AsU32(arg(0)));
            return set(value);
        }
        if (inst.type == Ir::Type::B32) {
            return set(IsLogical(program_.Value(args[0]).type) ? BoolToU32(arg(0))
                                                               : AsU32(arg(0)));
        }
        return Fail("extend_type", Ir::TypeName(inst.type));
    }
    case Ir::Op::IAdd:
    case Ir::Op::ISub:
    case Ir::Op::IMul: {
        if (!need(2)) return false;
        if (const Sirit::Id folded = FoldAluConst(inst.op, type, arg(0), arg(1));
            folded.value != 0) {
            return set(folded);
        }
        Sirit::Id id{};
        if (inst.op == Ir::Op::IAdd) {
            id = module_.OpIAdd(type, arg(0), arg(1));
        } else if (inst.op == Ir::Op::ISub) {
            id = module_.OpISub(type, arg(0), arg(1));
        } else {
            id = module_.OpIMul(type, arg(0), arg(1));
        }
        return set(id);
    }
    case Ir::Op::IMulHi: {
        if (!need(2)) return false;
        const bool signed_op = (inst.flags & Ir::FlagSigned) != 0;
        const Sirit::Id component = signed_op ? T(Basic::I32) : T(Basic::U32);
        const Sirit::Id pair = module_.TypeStruct(std::span<const Sirit::Id>({component, component}));
        const Sirit::Id product =
            signed_op
                ? module_.OpSMulExtended(pair, AsI32(arg(0)), AsI32(arg(1)))
                : module_.OpUMulExtended(pair, AsU32(arg(0)), AsU32(arg(1)));
        const Sirit::Id high =
            NoteType(module_.OpCompositeExtract(component, product, 1u), component);
        return set(As(high, T(Basic::U32)));
    }
    case Ir::Op::IMin:
    case Ir::Op::IMax: {
        if (!need(2)) return false;
        const bool signed_op = (inst.flags & Ir::FlagSigned) != 0;
        const Sirit::Id component = signed_op ? T(Basic::I32) : T(Basic::U32);
        const Sirit::Id a = signed_op ? AsI32(arg(0)) : AsU32(arg(0));
        const Sirit::Id b = signed_op ? AsI32(arg(1)) : AsU32(arg(1));
        const Sirit::Id result = NoteType(
            inst.op == Ir::Op::IMin
                ? (signed_op ? module_.OpSMin(component, a, b) : module_.OpUMin(component, a, b))
                : (signed_op ? module_.OpSMax(component, a, b) : module_.OpUMax(component, a, b)),
            component);
        return set(As(result, type));
    }
    case Ir::Op::IAbs:
        if (!need(1)) return false;
        return set(As(NoteType(module_.OpSAbs(T(Basic::I32), AsI32(arg(0))), T(Basic::I32)),
                      type));
    case Ir::Op::INeg:
        if (!need(1)) return false;
        return set(As(NoteType(module_.OpSNegate(T(Basic::I32), AsI32(arg(0))), T(Basic::I32)),
                      type));
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluFloat(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    const auto float_arg = [&](u32 index) -> Sirit::Id {
        const Sirit::Id value = arg(index);
        const Ir::Type source = program_.Value(args[index]).type;
        if (source == inst.type) {
            return value;
        }
        if (IsFloat(source) && IsFloat(inst.type)) {
            return NoteType(module_.OpFConvert(type, value), type);
        }
        return As(value, type);
    };
    switch (inst.op) {
    case Ir::Op::FAdd:
    case Ir::Op::FSub:
    case Ir::Op::FMul:
    case Ir::Op::FFma: {
        if (!need(inst.op == Ir::Op::FFma ? 3 : 2)) return false;
        Sirit::Id id{};
        if (inst.op == Ir::Op::FAdd) id = module_.OpFAdd(type, arg(0), arg(1));
        if (inst.op == Ir::Op::FSub) id = module_.OpFSub(type, arg(0), arg(1));
        if (inst.op == Ir::Op::FMul) id = module_.OpFMul(type, arg(0), arg(1));
        if (inst.op == Ir::Op::FFma) id = module_.OpFma(type, arg(0), arg(1), arg(2));
        // The old backend decorates every FPAdd/FPMul/FPSub/FPDiv/FPFma with NoContraction
        // (emit_spirv_floating_point.cpp): a V_MAD_F32 is two GCN instructions that must not be
        // fused by the host compiler, or the result differs in the last bit. The v2 modules had
        // no decoration, so RADV was free to contract them; in inFAMOUS's iterative particle
        // compute that ULP difference grew into diverging buffers.
        module_.Decorate(id, spv::Decoration::NoContraction);
        return set(id);
    }
    case Ir::Op::FMin:
    case Ir::Op::FMax: {
        if (!need(2)) return false;
        return set(inst.op == Ir::Op::FMin ? module_.OpFMin(type, arg(0), arg(1))
                                           : module_.OpFMax(type, arg(0), arg(1)));
    }
    case Ir::Op::FMin3:
    case Ir::Op::FMax3: {
        if (!need(3)) return false;
        const Sirit::Id lo = inst.op == Ir::Op::FMin3 ? module_.OpFMin(type, arg(0), arg(1))
                                                       : module_.OpFMax(type, arg(0), arg(1));
        return set(inst.op == Ir::Op::FMin3 ? module_.OpFMin(type, lo, arg(2))
                                            : module_.OpFMax(type, lo, arg(2)));
    }
    case Ir::Op::FMed3: {
        if (!need(3)) return false;
        const Sirit::Id min = module_.OpFMin(type, arg(0), arg(1));
        const Sirit::Id max = module_.OpFMax(type, arg(0), arg(1));
        return set(module_.OpFMax(type, min, module_.OpFMin(type, max, arg(2))));
    }
    case Ir::Op::FNeg:
        if (!need(1)) return false;
        return set(module_.OpFNegate(type, float_arg(0)));
    case Ir::Op::FAbs:
        if (!need(1)) return false;
        return set(module_.OpFAbs(type, float_arg(0)));
    case Ir::Op::FFloor:
    case Ir::Op::FCeil:
    case Ir::Op::FTrunc:
    case Ir::Op::FRndNe:
    case Ir::Op::FFract:
    case Ir::Op::FExp2:
    case Ir::Op::FLog2:
    case Ir::Op::FRcp:
    case Ir::Op::FRsqrt:
    case Ir::Op::FSqrt:
    case Ir::Op::FSin:
    case Ir::Op::FCos: {
        if (!need(1)) return false;
        const Sirit::Id x = arg(0);
        switch (inst.op) {
        case Ir::Op::FFloor: return set(module_.OpFloor(type, x));
        case Ir::Op::FCeil: return set(module_.OpCeil(type, x));
        case Ir::Op::FTrunc: return set(module_.OpTrunc(type, x));
        case Ir::Op::FRndNe: return set(module_.OpRoundEven(type, x));
        case Ir::Op::FFract: return set(module_.OpFract(type, x));
        case Ir::Op::FExp2: return set(module_.OpExp2(type, x));
        case Ir::Op::FLog2: return set(module_.OpLog2(type, x));
        case Ir::Op::FRcp: {
            // ConstInt is a raw word: the integer literal 1 as a float is the smallest
            // denormal, not 1.0, and every reciprocal of a normal value would be zero.
            const Sirit::Id one = type.value == T(Basic::F64).value
                                      ? ConstInt(type, std::bit_cast<u64>(1.0))
                                      : ConstF32(1.0f);
            return set(module_.OpFDiv(type, one, x));
        }
        case Ir::Op::FRsqrt: return set(module_.OpInverseSqrt(type, x));
        case Ir::Op::FSqrt: return set(module_.OpSqrt(type, x));
        case Ir::Op::FSin:
        case Ir::Op::FCos: {
            // GCN's V_SIN/V_COS take revolutions: the old frontend multiplies by 2π before the
            // instruction (EmitFPSin/EmitFPCos in emit_spirv_floating_point.cpp). Without the
            // same multiply the module computes a different function; inFAMOUS cs 58652d72
            // feeds the result into fract(x*x*0.875969) and the particle positions diverged.
            const Sirit::Id turns = module_.OpFMul(type, ConstF32(6.28318548f), x);
            return set(inst.op == Ir::Op::FSin ? module_.OpSin(type, turns)
                                               : module_.OpCos(type, turns));
        }
        default: return Fail("alu_op", Ir::OpName(inst.op));
        }
    }
    case Ir::Op::FLdexp: {
        if (!need(2)) return false;
        return set(module_.OpLdexp(type, arg(0), AsI32(arg(1))));
    }
    case Ir::Op::FConvert:
        if (!need(1)) return false;
        return set(module_.OpFConvert(type, arg(0)));
    case Ir::Op::FIsNan:
        if (!need(1)) return false;
        return set(module_.OpIsNan(T(Basic::Bool), arg(0)));
    case Ir::Op::FIsInf:
        if (!need(1)) return false;
        return set(module_.OpIsInf(T(Basic::Bool), arg(0)));
    case Ir::Op::FPClass: {
        if (!need(1)) return false;
        // V_CMP_CLASS_F32's class operand is a 10-bit mask: sNaN, qNaN, -inf, -normal,
        // -subnormal, -0, +0, +subnormal, +normal, +inf. There is no SPIR-V OpClass, so the
        // mask is rebuilt from the IEEE fields of the source bits, exactly as ir/interp.cpp does.
        if (program_.Value(args[0]).type == Ir::Type::F64) {
            return Fail("alu_op", "FPClass F64");
        }
        const Sirit::Id word_type = T(Basic::U32);
        const Sirit::Id bits = AsU32(arg(0));
        const Sirit::Id exponent =
            module_.OpBitwiseAnd(word_type, module_.OpShiftRightLogical(word_type, bits, ConstU32(23)),
                                 ConstU32(0xFF));
        const Sirit::Id mantissa = module_.OpBitwiseAnd(word_type, bits, ConstU32(0x7FFFFF));
        const Sirit::Id sign =
            module_.OpINotEqual(T(Basic::Bool),
                                module_.OpShiftRightLogical(word_type, bits, ConstU32(31)),
                                ConstU32(0));
        const Sirit::Id exp_all =
            module_.OpIEqual(T(Basic::Bool), exponent, ConstU32(0xFF));
        const Sirit::Id exp_zero = module_.OpIEqual(T(Basic::Bool), exponent, ConstU32(0));
        const Sirit::Id man_zero = module_.OpIEqual(T(Basic::Bool), mantissa, ConstU32(0));
        const Sirit::Id quiet = module_.OpINotEqual(
            T(Basic::Bool),
            module_.OpBitwiseAnd(word_type, mantissa, ConstU32(0x400000)), ConstU32(0));
        const auto choose = [&](Sirit::Id condition, u32 when_true, u32 when_false) {
            return module_.OpSelect(word_type, condition, ConstU32(when_true), ConstU32(when_false));
        };
        const Sirit::Id nan = choose(quiet, 1u << 1, 1u << 0);
        const Sirit::Id inf = choose(sign, 1u << 2, 1u << 9);
        const Sirit::Id zero = choose(sign, 1u << 5, 1u << 6);
        const Sirit::Id subnormal = choose(sign, 1u << 4, 1u << 7);
        const Sirit::Id normal = choose(sign, 1u << 3, 1u << 8);
        const Sirit::Id finite =
            module_.OpSelect(word_type, exp_zero,
                             module_.OpSelect(word_type, man_zero, zero, subnormal), normal);
        const Sirit::Id special = module_.OpSelect(word_type, man_zero, inf, nan);
        return set(module_.OpSelect(word_type, exp_all, special, finite));
    }
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluCompare(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    switch (inst.op) {
    case Ir::Op::FCmp: {
        if (!need(2)) return false;
        const Sirit::Id a = arg(0);
        const Sirit::Id b = arg(1);
        const auto cond = static_cast<Ir::FpCond>(inst.imm);
        Sirit::Id result{};
        switch (cond) {
        case Ir::FpCond::F: result = ConstBool(false); break;
        case Ir::FpCond::Tru: result = ConstBool(true); break;
        case Ir::FpCond::O:
            result = module_.OpLogicalAnd(
                T(Basic::Bool), module_.OpFOrdEqual(T(Basic::Bool), a, a),
                module_.OpFOrdEqual(T(Basic::Bool), b, b));
            break;
        case Ir::FpCond::U:
            result = module_.OpLogicalOr(
                T(Basic::Bool), module_.OpFUnordNotEqual(T(Basic::Bool), a, a),
                module_.OpFUnordNotEqual(T(Basic::Bool), b, b));
            break;
        case Ir::FpCond::Lt: result = module_.OpFOrdLessThan(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Eq: result = module_.OpFOrdEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Le: result = module_.OpFOrdLessThanEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Gt: result = module_.OpFOrdGreaterThan(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Lg: result = module_.OpFOrdNotEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Ge: result = module_.OpFOrdGreaterThanEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Nlt: result = module_.OpFUnordGreaterThanEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Nle: result = module_.OpFUnordGreaterThan(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Ngt: result = module_.OpFUnordLessThanEqual(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Nge: result = module_.OpFUnordLessThan(T(Basic::Bool), a, b); break;
        case Ir::FpCond::Nlg: result = module_.OpFUnordEqual(T(Basic::Bool), a, b); break;
        }
        return set(result);
    }
    case Ir::Op::ICmp: {
        if (!need(2)) return false;
        const bool signed_op = (inst.flags & Ir::FlagSigned) != 0;
        const bool wide = program_.Value(args[0]).type == Ir::Type::B64 ||
                          program_.Value(args[1]).type == Ir::Type::B64;
        Sirit::Id component{};
        if (wide) {
            component = signed_op ? T(Basic::I64) : T(Basic::U64);
        } else {
            component = signed_op ? T(Basic::I32) : T(Basic::U32);
        }
        const auto as_component = [&](u32 index) {
            const Sirit::Id value = arg(index);
            if (wide) {
                return signed_op ? AsI64(value) : AsU64(value);
            }
            return signed_op ? AsI32(value) : AsU32(value);
        };
        Sirit::Id a = as_component(0);
        Sirit::Id b = as_component(1);
        const auto cond = static_cast<Ir::IntCond>(inst.imm);
        if (stage_ != Stage::Compute && subgroup_size_ == 32 &&
            (cond == Ir::IntCond::Eq || cond == Ir::IntCond::Ne)) {
            const auto clip = [&](u32 id, Sirit::Id value) {
                Sirit::Id live = live_mask_;
                if (!wide) {
                    live = wave_masks_[id] == 4 ? ConstU32(0)
                        : module_.OpUConvert(T(Basic::U32), live_mask_);
                }
                if (signed_op) live = module_.OpBitcast(component, live);
                return module_.OpBitwiseAnd(component, value, live);
            };
            u64 bits = 1;
            u32 width = 0;
            if (args[0] < wave_masks_.size() && wave_masks_[args[0]] &&
                ConstantOf(b, bits, width) && bits == 0) {
                a = clip(args[0], a);
            }
            if (args[1] < wave_masks_.size() && wave_masks_[args[1]] &&
                ConstantOf(a, bits, width) && bits == 0) {
                b = clip(args[1], b);
            }
        }
        Sirit::Id result{};
        switch (cond) {
        case Ir::IntCond::Eq: result = module_.OpIEqual(T(Basic::Bool), a, b); break;
        case Ir::IntCond::Ne: result = module_.OpINotEqual(T(Basic::Bool), a, b); break;
        case Ir::IntCond::Lt:
            result = signed_op ? module_.OpSLessThan(T(Basic::Bool), a, b)
                               : module_.OpULessThan(T(Basic::Bool), a, b);
            break;
        case Ir::IntCond::Le:
            result = signed_op ? module_.OpSLessThanEqual(T(Basic::Bool), a, b)
                               : module_.OpULessThanEqual(T(Basic::Bool), a, b);
            break;
        case Ir::IntCond::Gt:
            result = signed_op ? module_.OpSGreaterThan(T(Basic::Bool), a, b)
                               : module_.OpUGreaterThan(T(Basic::Bool), a, b);
            break;
        case Ir::IntCond::Ge:
            result = signed_op ? module_.OpSGreaterThanEqual(T(Basic::Bool), a, b)
                               : module_.OpUGreaterThanEqual(T(Basic::Bool), a, b);
            break;
        case Ir::IntCond::F: result = ConstBool(false); break;
        case Ir::IntCond::Tru: result = ConstBool(true); break;
        }
        (void)component;
        return set(result);
    }
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluBit(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    switch (inst.op) {
    case Ir::Op::And:
    case Ir::Op::Or:
    case Ir::Op::Xor: {
        if (!need(2)) return false;
        if (IsLogical(inst.type)) {
            const Sirit::Id a = arg(0);
            const Sirit::Id b = arg(1);
            Sirit::Id id{};
            if (inst.op == Ir::Op::And) id = module_.OpLogicalAnd(type, a, b);
            if (inst.op == Ir::Op::Or) id = module_.OpLogicalOr(type, a, b);
            if (inst.op == Ir::Op::Xor) id = module_.OpLogicalNotEqual(type, a, b);
            return set(id);
        }
        if (const Sirit::Id folded = FoldAluConst(inst.op, type, arg(0), arg(1));
            folded.value != 0) {
            return set(folded);
        }
        if (inst.op == Ir::Op::And) return set(module_.OpBitwiseAnd(type, arg(0), arg(1)));
        if (inst.op == Ir::Op::Or) return set(module_.OpBitwiseOr(type, arg(0), arg(1)));
        return set(module_.OpBitwiseXor(type, arg(0), arg(1)));
    }
    case Ir::Op::Not: {
        if (!need(1)) return false;
        if (IsLogical(inst.type)) return set(module_.OpLogicalNot(type, arg(0)));
        u64 bits = 0;
        u32 width = 0;
        if (ConstantOf(arg(0), bits, width) && width == BasicWidth(type)) {
            const u64 mask = width == 64 ? ~u64{0} : (u64{1} << width) - 1;
            return set(ConstInt(type, ~bits & mask));
        }
        return set(module_.OpNot(type, arg(0)));
    }
    case Ir::Op::Shl:
    case Ir::Op::ShrL:
    case Ir::Op::ShrA: {
        if (!need(2)) return false;
        const u32 width = inst.type == Ir::Type::B64 ? 63 : 31;
        u64 value_bits = 0;
        u64 shift_bits = 0;
        u32 value_width = 0;
        u32 shift_width = 0;
        const u32 bits = inst.type == Ir::Type::B64 ? 64 : 32;
        // A constant shift count folds before the masked amount is emitted: the amount would be
        // an OpBitwiseAnd result, which is never itself a tracked constant.
        const bool constant_shift = ConstantOf(arg(1), shift_bits, shift_width);
        if (ConstantOf(arg(0), value_bits, value_width) && value_width == bits &&
            constant_shift) {
            const u32 shift = u32(shift_bits) & (bits - 1);
            const u64 mask = bits == 64 ? ~u64{0} : (u64{1} << bits) - 1;
            u64 result = 0;
            if (inst.op == Ir::Op::Shl) {
                result = (value_bits << shift) & mask;
            } else if (inst.op == Ir::Op::ShrL) {
                result = (value_bits & mask) >> shift;
            } else {
                const s64 signed_value =
                    bits == 64 ? s64(value_bits) : s64(s32(u32(value_bits)));
                result = u64(signed_value >> shift) & mask;
            }
            return set(ConstInt(type, result));
        }
        Sirit::Id amount = module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)), ConstU32(width));
        if (inst.type == Ir::Type::B64) {
            amount = module_.OpUConvert(T(Basic::U64), amount);
        }
        if (inst.op == Ir::Op::Shl) {
            return set(module_.OpShiftLeftLogical(type, arg(0), amount));
        }
        if (inst.op == Ir::Op::ShrL) {
            return set(module_.OpShiftRightLogical(type, arg(0), amount));
        }
        const Sirit::Id signed_type = SignedTypeOf(inst.type);
        const Sirit::Id shifted = module_.OpShiftRightArithmetic(
            signed_type, As(arg(0), signed_type), amount);
        return set(As(NoteType(shifted, signed_type), type));
    }
    case Ir::Op::BitReverse:
        if (!need(1)) return false;
        return set(module_.OpBitReverse(type, arg(0)));
    case Ir::Op::BitCount: {
        if (!need(1)) return false;
        if (program_.Value(args[0]).type == Ir::Type::B64) {
            const Sirit::Id count = module_.OpBitCount(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), count));
        }
        return set(module_.OpBitCount(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindLsb: {
        if (!need(1)) return false;
        if (program_.Value(args[0]).type == Ir::Type::B64) {
            const Sirit::Id found = module_.OpFindILsb(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), found));
        }
        return set(module_.OpFindILsb(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindMsb: {
        if (!need(1)) return false;
        if (program_.Value(args[0]).type == Ir::Type::B64) {
            const Sirit::Id found = module_.OpFindUMsb(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), found));
        }
        return set(module_.OpFindUMsb(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindSMsb: {
        if (!need(1)) return false;
        if (program_.Value(args[0]).type == Ir::Type::B64) {
            const Sirit::Id found = module_.OpFindSMsb(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), found));
        }
        return set(module_.OpFindSMsb(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::Bfe: {
        if (!need(3)) return false;
        const bool signed_op = (inst.flags & Ir::FlagSigned) != 0;
        const Sirit::Id result =
            signed_op ? NoteType(module_.OpBitFieldSExtract(T(Basic::I32), AsI32(arg(0)),
                                                            AsU32(arg(1)), AsU32(arg(2))),
                                 T(Basic::I32))
                      : module_.OpBitFieldUExtract(T(Basic::U32), AsU32(arg(0)), AsU32(arg(1)),
                                                   AsU32(arg(2)));
        return set(As(result, type));
    }
    case Ir::Op::Bfi: {
        if (!need(4)) return false;
        if (inst.type == Ir::Type::B64) {
            return set(module_.OpBitFieldInsert(T(Basic::U64), AsU64(arg(0)), AsU64(arg(1)),
                                                AsU32(arg(2)), AsU32(arg(3))));
        }
        return set(module_.OpBitFieldInsert(T(Basic::U32), AsU32(arg(0)), AsU32(arg(1)),
                                            AsU32(arg(2)), AsU32(arg(3))));
    }
    case Ir::Op::Bfm: {
        if (!need(2)) return false;
        return set(module_.OpBitFieldInsert(T(Basic::U32), ConstU32(0), ConstU32(0xFFFFFFFFu),
                                            AsU32(arg(1)), AsU32(arg(0))));
    }
    case Ir::Op::AlignBit:
    case Ir::Op::AlignByte: {
        if (!need(3)) return false;
        const Sirit::Id high = module_.OpUConvert(T(Basic::U64), AsU32(arg(0)));
        const Sirit::Id low = module_.OpUConvert(T(Basic::U64), AsU32(arg(1)));
        const Sirit::Id joined = module_.OpBitwiseOr(
            T(Basic::U64), module_.OpShiftLeftLogical(T(Basic::U64), high, ConstU32(32)), low);
        const Sirit::Id shift = inst.op == Ir::Op::AlignByte
                                    ? module_.OpIMul(T(Basic::U32),
                                                     module_.OpBitwiseAnd(T(Basic::U32),
                                                                          AsU32(arg(2)),
                                                                          ConstU32(3)),
                                                     ConstU32(8))
                                    : module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(2)),
                                                           ConstU32(31));
        const Sirit::Id shifted = module_.OpShiftRightLogical(T(Basic::U64), joined, shift);
        return set(module_.OpUConvert(T(Basic::U32), shifted));
    }
    case Ir::Op::SadU32: {
        if (!need(3)) return false;
        const Sirit::Id a = AsU32(arg(0));
        const Sirit::Id b = AsU32(arg(1));
        const Sirit::Id max = module_.OpUMax(T(Basic::U32), a, b);
        const Sirit::Id min = module_.OpUMin(T(Basic::U32), a, b);
        return set(module_.OpIAdd(T(Basic::U32), module_.OpISub(T(Basic::U32), max, min),
                                  AsU32(arg(2))));
    }
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluLane(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    switch (inst.op) {
    case Ir::Op::Select: {
        if (!need(3)) return false;
        const Sirit::Id condition = As(arg(0), T(Basic::Bool));
        return set(module_.OpSelect(type, condition, As(arg(1), type), As(arg(2), type)));
    }
    case Ir::Op::LaneSelect:
    case Ir::Op::LaneMask: {
        if (!need(inst.op == Ir::Op::LaneSelect ? 3 : 1)) return false;
        if (inst.op == Ir::Op::LaneSelect && (inst.flags & Ir::FlagRegionMerge) != 0 &&
            LaneRegionsEmitted()) {
            // A lane region's merge: the active lanes' value from the region, the others' from
            // before it (spirv_lane_region.cpp).
            return set(module_.OpPhi(type, arg(1), region_tail_, arg(2), region_header_));
        }
        const Sirit::Id condition = LaneBit(args[0]);
        if (inst.op == Ir::Op::LaneMask) {
            return set(condition);
        }
        u64 condition_bits = 0;
        u32 condition_width = 0;
        if (ConstantOf(condition, condition_bits, condition_width) && condition_width == 1) {
            // A constant mask (the entry EXEC before any narrowing, a folded VCC): the select is
            // one of its operands, and no per-lane test survives. The operand may carry the
            // natural type of its register, while the IR result is `type`.
            return set(As(condition_bits != 0 ? arg(1) : arg(2), type));
        }
        return set(module_.OpSelect(type, condition, As(arg(1), type), As(arg(2), type)));
    }
    case Ir::Op::Ballot: {
        if (!need(1)) return false;
        return set(BallotMask(As(arg(0), T(Basic::Bool))));
    }
    case Ir::Op::QuadMask: {
        if (!need(1)) return false;
        u64 bits = 0;
        u32 width = 0;
        if (ConstantOf(arg(0), bits, width) && width == 64) {
            const u64 spread =
                bits | (bits >> 1) | (bits >> 2) | (bits >> 3);
            const u64 seed = spread & 0x1111111111111111ull;
            return set(ConstU64(seed * 15u));
        }
        const Sirit::Id mask = AsU64(arg(0));
        const Sirit::Id spread = module_.OpBitwiseOr(
            T(Basic::U64), mask,
            module_.OpBitwiseOr(
                T(Basic::U64),
                module_.OpShiftRightLogical(T(Basic::U64), mask, ConstU32(1)),
                module_.OpBitwiseOr(
                    T(Basic::U64),
                    module_.OpShiftRightLogical(T(Basic::U64), mask, ConstU32(2)),
                    module_.OpShiftRightLogical(T(Basic::U64), mask, ConstU32(3)))));
        const Sirit::Id seed = module_.OpBitwiseAnd(
            T(Basic::U64), spread, ConstU64(0x1111111111111111ull));
        return set(module_.OpIMul(T(Basic::U64), seed, ConstU64(15)));
    }
    case Ir::Op::Mbcnt: {
        if (!need(2)) return false;
        const Sirit::Id lane = SubgroupLane();
        const Sirit::Id half = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(31));
        const Sirit::Id below64 = module_.OpISub(
            T(Basic::U64),
            module_.OpShiftLeftLogical(T(Basic::U64), ConstU64(1),
                                       module_.OpUConvert(T(Basic::U64), half)),
            ConstU64(1));
        const Sirit::Id below = module_.OpUConvert(T(Basic::U32), below64);
        const Sirit::Id high_lane =
            module_.OpUGreaterThanEqual(T(Basic::Bool), lane, ConstU32(32));
        const bool high = (inst.flags & Ir::FlagHigh) != 0;
        const Sirit::Id active =
            high ? module_.OpSelect(T(Basic::U32), high_lane, below, ConstU32(0))
                 : module_.OpSelect(T(Basic::U32), high_lane, ConstU32(0xFFFFFFFFu), below);
        const Sirit::Id bits =
            module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)), active);
        const Sirit::Id count = module_.OpBitCount(T(Basic::U32), bits);
        return set(module_.OpIAdd(T(Basic::U32), AsU32(arg(0)), count));
    }
    case Ir::Op::ReadLane:
    case Ir::Op::ReadFirstLane: {
        if (!need(inst.op == Ir::Op::ReadLane ? 2 : 1)) return false;
        module_.AddCapability(spv::Capability::GroupNonUniform);
        if (inst.op == Ir::Op::ReadFirstLane) {
            module_.AddCapability(spv::Capability::GroupNonUniformBallot);
        } else {
            module_.AddCapability(spv::Capability::GroupNonUniformShuffle);
        }
        const Sirit::Id scope = ConstU32(3);
        const auto shuffle = [&](Sirit::Id scalar_type, Sirit::Id value, Sirit::Id lane) {
            if (SplitComputeWave()) return As(WaveShuffle(AsU32(value), lane), scalar_type);
            return module_.OpGroupNonUniformShuffle(scalar_type, scope, value, lane);
        };
        // V_READFIRSTLANE reads the lowest lane EXEC holds (lane 0 when EXEC is empty). The
        // module emulates EXEC, so every invocation stays active and BroadcastFirst would always
        // pick lane 0: a waterfall loop (one tile or material per pass) would then process the
        // first lane's value for every pass. The lane comes from EXEC and the shuffle reads it;
        // the ballot of the running invocations keeps it inside the wave the host launched.
        const bool first_from_exec = inst.op == Ir::Op::ReadFirstLane && args.size() >= 2;
        if (first_from_exec) {
            module_.AddCapability(spv::Capability::GroupNonUniformShuffle);
        }
        const auto first_exec_lane = [&]() {
            const Sirit::Id live = module_.OpBitwiseAnd(T(Basic::U64), AsU64(arg(1)),
                                                        BallotMask(ConstBool(true)));
            const Sirit::Id low = module_.OpUConvert(
                T(Basic::U32), module_.OpBitwiseAnd(T(Basic::U64), live, ConstU64(0xFFFFFFFFu)));
            const Sirit::Id high = module_.OpUConvert(
                T(Basic::U32), module_.OpShiftRightLogical(T(Basic::U64), live, ConstU32(32)));
            const Sirit::Id low_lane = module_.OpFindILsb(T(Basic::U32), low);
            const Sirit::Id high_lane =
                module_.OpIAdd(T(Basic::U32), module_.OpFindILsb(T(Basic::U32), high), ConstU32(32));
            const Sirit::Id zero = ConstU32(0);
            return module_.OpSelect(
                T(Basic::U32), module_.OpINotEqual(T(Basic::Bool), low, zero), low_lane,
                module_.OpSelect(T(Basic::U32), module_.OpINotEqual(T(Basic::Bool), high, zero),
                                 high_lane, zero));
        };
        if (inst.type == Ir::Type::B64) {
            const Sirit::Id value = AsU64(arg(0));
            const Sirit::Id low = module_.OpUConvert(
                T(Basic::U32), module_.OpBitwiseAnd(T(Basic::U64), value, ConstU64(0xFFFFFFFFu)));
            const Sirit::Id high = module_.OpUConvert(
                T(Basic::U32), module_.OpShiftRightLogical(T(Basic::U64), value, ConstU32(32)));
            const Sirit::Id lane = inst.op == Ir::Op::ReadLane
                                       ? module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)),
                                                              ConstU32(63))
                                       : (first_from_exec ? first_exec_lane() : ConstU32(0));
            Sirit::Id out_low{};
            Sirit::Id out_high{};
            if (inst.op == Ir::Op::ReadLane || first_from_exec || SplitComputeWave()) {
                out_low = shuffle(T(Basic::U32), low, lane);
                out_high = shuffle(T(Basic::U32), high, lane);
            } else {
                out_low = module_.OpGroupNonUniformBroadcastFirst(T(Basic::U32), scope, low);
                out_high = module_.OpGroupNonUniformBroadcastFirst(T(Basic::U32), scope, high);
            }
            const Sirit::Id high64 = module_.OpShiftLeftLogical(
                T(Basic::U64), module_.OpUConvert(T(Basic::U64), out_high), ConstU32(32));
            return set(module_.OpBitwiseOr(T(Basic::U64),
                                           module_.OpUConvert(T(Basic::U64), out_low), high64));
        }
        if (first_from_exec) {
            return set(shuffle(type, arg(0), first_exec_lane()));
        }
        if (inst.op == Ir::Op::ReadFirstLane && SplitComputeWave()) {
            return set(shuffle(type, arg(0), ConstU32(0)));
        }
        if (inst.op == Ir::Op::ReadFirstLane) {
            return set(module_.OpGroupNonUniformBroadcastFirst(type, scope, arg(0)));
        }
        const Sirit::Id lane =
            module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)), ConstU32(63));
        return set(shuffle(type, arg(0), lane));
    }
    case Ir::Op::WriteLane: {
        if (!need(3)) return false;
        const Sirit::Id lane = module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(2)), ConstU32(63));
        const Sirit::Id condition =
            module_.OpIEqual(T(Basic::Bool), lane, SubgroupLane());
        return set(module_.OpSelect(type, condition, arg(1), arg(0)));
    }
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

bool Builder::EmitAluConvert(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type) {
    const auto arg = [&](u32 index) { return Value(args[index]); };
    const auto need = [&](u32 count) {
        if (args.size() < count) {
            return Fail("bad_operands", std::string(Ir::OpName(inst.op)));
        }
        return true;
    };
    const auto set = [&](Sirit::Id id) {
        SetValue(inst.result, id, type);
        return true;
    };
    switch (inst.op) {
    case Ir::Op::CvtFToI:
    case Ir::Op::CvtFToU: {
        if (!need(1)) return false;
        const bool signed_op = inst.op == Ir::Op::CvtFToI;
        const Sirit::Id result_type = signed_op ? T(Basic::I32) : T(Basic::U32);
        const Sirit::Id result = NoteType(
            signed_op ? module_.OpConvertFToS(result_type, arg(0))
                      : module_.OpConvertFToU(result_type, arg(0)),
            result_type);
        return set(As(result, type));
    }
    case Ir::Op::CvtIToF:
    case Ir::Op::CvtUToF: {
        if (!need(1)) return false;
        const bool signed_op = inst.op == Ir::Op::CvtIToF;
        return set(signed_op ? module_.OpConvertSToF(type, AsI32(arg(0)))
                             : module_.OpConvertUToF(type, AsU32(arg(0))));
    }
    case Ir::Op::F32ToF16:
        if (!need(1)) return false;
        return set(module_.OpFConvert(T(Basic::F16), AsF32(arg(0))));
    case Ir::Op::F16ToF32:
        if (!need(1)) return false;
        return set(module_.OpFConvert(T(Basic::F32), AsF16(arg(0))));
    case Ir::Op::Pack2xF16: {
        if (!need(2)) return false;
        // The same GLSL pack the old backend emits for V_CVT_PKRTZ_F16_F32; its RADV lowering
        // is the hardware's truncating pack, which two rounding OpFConverts do not reproduce.
        const std::vector<Sirit::Id> values{AsF32(arg(0)), AsF32(arg(1))};
        const Sirit::Id pair =
            module_.OpCompositeConstruct(Vec(T(Basic::F32), 2), values);
        return set(module_.OpPackHalf2x16(T(Basic::U32), pair));
    }
    case Ir::Op::UnpackF16: {
        if (!need(1)) return false;
        const bool high = (inst.flags & Ir::FlagHigh) != 0;
        Sirit::Id bits = AsU32(arg(0));
        if (high) {
            bits = module_.OpShiftRightLogical(T(Basic::U32), bits, ConstU32(16));
        }
        const Sirit::Id low = module_.OpUConvert(T(Basic::U16), bits);
        return set(module_.OpBitcast(T(Basic::F16), low));
    }
    case Ir::Op::PackNormU16: {
        if (!need(2)) return false;
        // The old backend lowers Pack2x16(Unorm) to GLSL.std.450 OpPackUnorm2x16. The same
        // instruction is the only way to get the identical rounding (a hand-written
        // clamp/scale/truncate differs on ties and NaN handling).
        const std::vector<Sirit::Id> values{AsF32(arg(0)), AsF32(arg(1))};
        const Sirit::Id pair =
            module_.OpCompositeConstruct(Vec(T(Basic::F32), 2), values);
        return set(module_.OpPackUnorm2x16(T(Basic::U32), pair));
    }
    case Ir::Op::PackNormI16: {
        if (!need(2)) return false;
        // As above: the old backend emits OpPackSnorm2x16.
        const std::vector<Sirit::Id> values{AsF32(arg(0)), AsF32(arg(1))};
        const Sirit::Id pair =
            module_.OpCompositeConstruct(Vec(T(Basic::F32), 2), values);
        return set(module_.OpPackSnorm2x16(T(Basic::U32), pair));
    }
    case Ir::Op::PackU16: {
        if (!need(2)) return false;
        const Sirit::Id low = module_.OpUConvert(T(Basic::U32),
                                                  module_.OpUConvert(T(Basic::U16), AsU32(arg(0))));
        const Sirit::Id high = module_.OpShiftLeftLogical(
            T(Basic::U32),
            module_.OpUConvert(T(Basic::U32), module_.OpUConvert(T(Basic::U16), AsU32(arg(1)))),
            ConstU32(16));
        return set(module_.OpBitwiseOr(T(Basic::U32), low, high));
    }
    case Ir::Op::PackI16: {
        if (!need(2)) return false;
        const auto pack = [&](Sirit::Id value) {
            return module_.OpUConvert(
                T(Basic::U32),
                module_.OpBitcast(T(Basic::U16), module_.OpSConvert(T(Basic::I16), AsI32(value))));
        };
        return set(module_.OpBitwiseOr(T(Basic::U32), pack(arg(0)),
                                       module_.OpShiftLeftLogical(T(Basic::U32), pack(arg(1)),
                                                                  ConstU32(16))));
    }
    case Ir::Op::PackU8: {
        if (!need(3)) return false;
        // The old frontend rounds first, clamps, and only then replaces a NaN source with 0
        // (vector_alu_ops.cpp, V_CVT_PK_U8_F32). Adding 0.5 and truncating is not the same:
        // an exact tie rounds up there and to even here.
        const Sirit::Id source = AsF32(arg(0));
        Sirit::Id f = module_.OpRoundEven(T(Basic::F32), source);
        f = module_.OpFClamp(T(Basic::F32), f, ConstF32(0.0f), ConstF32(255.0f));
        f = module_.OpSelect(T(Basic::F32), module_.OpIsNan(T(Basic::Bool), source),
                             ConstF32(0.0f), f);
        const Sirit::Id byte =
            module_.OpBitwiseAnd(T(Basic::U32),
                                 module_.OpConvertFToU(T(Basic::U32), f), ConstU32(0xFF));
        const Sirit::Id shift = module_.OpIMul(
            T(Basic::U32),
            module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)), ConstU32(3)), ConstU32(8));
        const Sirit::Id mask = module_.OpNot(T(Basic::U32),
                                             module_.OpShiftLeftLogical(T(Basic::U32),
                                                                        ConstU32(0xFF), shift));
        return set(module_.OpBitwiseOr(
            T(Basic::U32),
            module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(2)), mask),
            module_.OpShiftLeftLogical(T(Basic::U32), byte, shift)));
    }
    default:
        return Fail("alu_op", Ir::OpName(inst.op));
    }
}

} // namespace GcnV2::Spirv
