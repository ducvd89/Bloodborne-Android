// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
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
    module_.AddCapability(spv::Capability::GroupNonUniformBallot);
    module_.AddCapability(spv::Capability::GroupNonUniform);
    const Sirit::Id ballot = module_.OpGroupNonUniformBallot(Vec(T(Basic::U32), 4),
                                                              ConstU32(3), predicate);
    const Sirit::Id low = module_.OpCompositeExtract(T(Basic::U32), ballot, 0u);
    const Sirit::Id high = module_.OpCompositeExtract(T(Basic::U32), ballot, 1u);
    const Sirit::Id high64 = module_.OpShiftLeftLogical(
        T(Basic::U64), module_.OpUConvert(T(Basic::U64), high), ConstU32(32));
    return module_.OpBitwiseOr(T(Basic::U64), module_.OpUConvert(T(Basic::U64), low), high64);
}

bool Builder::EmitAlu(const Ir::Block& block, const Ir::Inst& inst) {
    phase_ = "alu";
    const Sirit::Id type = TypeOf(inst.type);
    const auto arg = [&](u32 index) { return Value(inst.args[index]); };
    const auto need = [&](u32 count) {
        if (inst.args.size() < count) {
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
        const Ir::Type source = program_.Value(inst.args[index]).type;
        if (source == inst.type) {
            return value;
        }
        if (IsFloat(source) && IsFloat(inst.type)) {
            return NoteType(module_.OpFConvert(type, value), type);
        }
        return As(value, type);
    };
    switch (inst.op) {
    case Ir::Op::Nop:
        return true;
    case Ir::Op::Undef:
        return set(Undef(type));
    case Ir::Op::Const:
        return set(ConstInt(type, inst.imm));
    case Ir::Op::Copy:
        if (!need(1)) return false;
        return set(arg(0));
    case Ir::Op::Bitcast:
        if (!need(1)) return false;
        return set(As(arg(0), type));
    case Ir::Op::Make64: {
        if (!need(2)) return false;
        const Sirit::Id lo = module_.OpUConvert(T(Basic::U64), AsU32(arg(0)));
        const Sirit::Id hi = module_.OpShiftLeftLogical(
            T(Basic::U64), module_.OpUConvert(T(Basic::U64), AsU32(arg(1))), ConstU32(32));
        return set(module_.OpBitwiseOr(T(Basic::U64), lo, hi));
    }
    case Ir::Op::Lo32:
        if (!need(1)) return false;
        return set(module_.OpUConvert(T(Basic::U32), AsU64(arg(0))));
    case Ir::Op::Hi32:
        if (!need(1)) return false;
        return set(module_.OpUConvert(
            T(Basic::U32),
            module_.OpShiftRightLogical(T(Basic::U64), AsU64(arg(0)), ConstU32(32))));
    case Ir::Op::ZeroExtend:
    case Ir::Op::SignExtend: {
        if (!need(1)) return false;
        if (IsLogical(inst.type)) {
            return set(U32ToBool(arg(0)));
        }
        if (inst.type == Ir::Type::B64) {
            const Sirit::Id value =
                inst.op == Ir::Op::SignExtend ? module_.OpSConvert(T(Basic::U64), AsI32(arg(0)))
                                              : module_.OpUConvert(T(Basic::U64), AsU32(arg(0)));
            return set(value);
        }
        if (inst.type == Ir::Type::B32) {
            return set(IsLogical(program_.Value(inst.args[0]).type) ? BoolToU32(arg(0))
                                                                   : AsU32(arg(0)));
        }
        return Fail("extend_type", Ir::TypeName(inst.type));
    }
    case Ir::Op::IAdd:
    case Ir::Op::ISub:
    case Ir::Op::IMul: {
        if (!need(2)) return false;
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
        if (program_.Value(inst.args[0]).type == Ir::Type::F64) {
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
        const bool wide = program_.Value(inst.args[0]).type == Ir::Type::B64 ||
                          program_.Value(inst.args[1]).type == Ir::Type::B64;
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
        const Sirit::Id a = as_component(0);
        const Sirit::Id b = as_component(1);
        const auto cond = static_cast<Ir::IntCond>(inst.imm);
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
        if (inst.op == Ir::Op::And) return set(module_.OpBitwiseAnd(type, arg(0), arg(1)));
        if (inst.op == Ir::Op::Or) return set(module_.OpBitwiseOr(type, arg(0), arg(1)));
        return set(module_.OpBitwiseXor(type, arg(0), arg(1)));
    }
    case Ir::Op::Not:
        if (!need(1)) return false;
        if (IsLogical(inst.type)) return set(module_.OpLogicalNot(type, arg(0)));
        return set(module_.OpNot(type, arg(0)));
    case Ir::Op::Shl:
    case Ir::Op::ShrL:
    case Ir::Op::ShrA: {
        if (!need(2)) return false;
        const u32 width = inst.type == Ir::Type::B64 ? 63 : 31;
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
        if (program_.Value(inst.args[0]).type == Ir::Type::B64) {
            const Sirit::Id count = module_.OpBitCount(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), count));
        }
        return set(module_.OpBitCount(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindLsb: {
        if (!need(1)) return false;
        if (program_.Value(inst.args[0]).type == Ir::Type::B64) {
            const Sirit::Id found = module_.OpFindILsb(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), found));
        }
        return set(module_.OpFindILsb(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindMsb: {
        if (!need(1)) return false;
        if (program_.Value(inst.args[0]).type == Ir::Type::B64) {
            const Sirit::Id found = module_.OpFindUMsb(T(Basic::U64), AsU64(arg(0)));
            return set(module_.OpUConvert(T(Basic::U32), found));
        }
        return set(module_.OpFindUMsb(T(Basic::U32), AsU32(arg(0))));
    }
    case Ir::Op::FindSMsb: {
        if (!need(1)) return false;
        if (program_.Value(inst.args[0]).type == Ir::Type::B64) {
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
    case Ir::Op::Select: {
        if (!need(3)) return false;
        const Sirit::Id condition = As(arg(0), T(Basic::Bool));
        return set(module_.OpSelect(type, condition, arg(1), arg(2)));
    }
    case Ir::Op::LaneSelect:
    case Ir::Op::LaneMask: {
        if (!need(inst.op == Ir::Op::LaneSelect ? 3 : 1)) return false;
        const Sirit::Id mask = AsU64(arg(0));
        const Sirit::Id lane = module_.OpUConvert(T(Basic::U64), SubgroupLane());
        const Sirit::Id shifted = module_.OpShiftRightLogical(T(Basic::U64), mask, lane);
        const Sirit::Id bit = module_.OpUConvert(T(Basic::U32),
                                                  module_.OpBitwiseAnd(T(Basic::U64), shifted,
                                                                       ConstU64(1)));
        const Sirit::Id condition = module_.OpINotEqual(T(Basic::Bool), bit, ConstU32(0));
        if (inst.op == Ir::Op::LaneMask) {
            return set(condition);
        }
        return set(module_.OpSelect(type, condition, arg(1), arg(2)));
    }
    case Ir::Op::Ballot: {
        if (!need(1)) return false;
        return set(BallotMask(As(arg(0), T(Basic::Bool))));
    }
    case Ir::Op::QuadMask: {
        if (!need(1)) return false;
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
        if (inst.type == Ir::Type::B64) {
            const Sirit::Id value = AsU64(arg(0));
            const Sirit::Id low = module_.OpUConvert(
                T(Basic::U32), module_.OpBitwiseAnd(T(Basic::U64), value, ConstU64(0xFFFFFFFFu)));
            const Sirit::Id high = module_.OpUConvert(
                T(Basic::U32), module_.OpShiftRightLogical(T(Basic::U64), value, ConstU32(32)));
            const Sirit::Id lane = inst.op == Ir::Op::ReadLane
                                       ? module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)),
                                                              ConstU32(63))
                                       : ConstU32(0);
            Sirit::Id out_low{};
            Sirit::Id out_high{};
            if (inst.op == Ir::Op::ReadLane) {
                out_low = module_.OpGroupNonUniformShuffle(T(Basic::U32), scope, low, lane);
                out_high = module_.OpGroupNonUniformShuffle(T(Basic::U32), scope, high, lane);
            } else {
                out_low = module_.OpGroupNonUniformBroadcastFirst(T(Basic::U32), scope, low);
                out_high = module_.OpGroupNonUniformBroadcastFirst(T(Basic::U32), scope, high);
            }
            const Sirit::Id high64 = module_.OpShiftLeftLogical(
                T(Basic::U64), module_.OpUConvert(T(Basic::U64), out_high), ConstU32(32));
            return set(module_.OpBitwiseOr(T(Basic::U64),
                                           module_.OpUConvert(T(Basic::U64), out_low), high64));
        }
        if (inst.op == Ir::Op::ReadFirstLane) {
            return set(module_.OpGroupNonUniformBroadcastFirst(type, scope, arg(0)));
        }
        const Sirit::Id lane =
            module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(1)), ConstU32(63));
        return set(module_.OpGroupNonUniformShuffle(type, scope, arg(0), lane));
    }
    case Ir::Op::WriteLane: {
        if (!need(3)) return false;
        const Sirit::Id lane = module_.OpBitwiseAnd(T(Basic::U32), AsU32(arg(2)), ConstU32(63));
        const Sirit::Id condition =
            module_.OpIEqual(T(Basic::Bool), lane, SubgroupLane());
        return set(module_.OpSelect(type, condition, arg(1), arg(0)));
    }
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
