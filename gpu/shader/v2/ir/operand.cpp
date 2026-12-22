// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: machine operands -> typed SSA values. Inline constants,
// literals, SGPR/VGPR pairs, VCC/EXEC halves, SDWA selection and the abs/neg input modifiers
// are all resolved here, in one place shared by the scalar and vector files.
#include <bit>
#include <numbers>
#include <optional>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

namespace {

using GcnV2::OperandField;

std::optional<u32> ConstantBits32(const GcnV2::InstOperand& operand) {
    switch (operand.field) {
    case OperandField::ConstZero:
        return 0U;
    case OperandField::SignedConstIntPos:
        return u32(operand.code - GcnV2::SignedConstIntPosMin + 1);
    case OperandField::SignedConstIntNeg:
        return std::bit_cast<u32>(-s32(operand.code) + GcnV2::SignedConstIntNegMin - 1);
    case OperandField::LiteralConst:
        return operand.code;
    case OperandField::ConstFloatPos_1_0:
        return std::bit_cast<u32>(1.0f);
    case OperandField::ConstFloatPos_0_5:
        return std::bit_cast<u32>(0.5f);
    case OperandField::ConstFloatPos_2_0:
        return std::bit_cast<u32>(2.0f);
    case OperandField::ConstFloatPos_4_0:
        return std::bit_cast<u32>(4.0f);
    case OperandField::ConstFloatNeg_0_5:
        return std::bit_cast<u32>(-0.5f);
    case OperandField::ConstFloatNeg_1_0:
        return std::bit_cast<u32>(-1.0f);
    case OperandField::ConstFloatNeg_2_0:
        return std::bit_cast<u32>(-2.0f);
    case OperandField::ConstFloatNeg_4_0:
        return std::bit_cast<u32>(-4.0f);
    case OperandField::Inv2Pi:
        return std::bit_cast<u32>(1.0f / (2.0f * std::numbers::pi_v<float>));
    default:
        return std::nullopt;
    }
}

std::optional<u64> ConstantBits64(const GcnV2::InstOperand& operand, bool is_float) {
    switch (operand.field) {
    case OperandField::ConstZero:
        return u64{0};
    case OperandField::SignedConstIntPos:
        return u64(s64(operand.code - GcnV2::SignedConstIntPosMin + 1));
    case OperandField::SignedConstIntNeg:
        return std::bit_cast<u64>(s64(-s32(operand.code) + GcnV2::SignedConstIntNegMin - 1));
    case OperandField::LiteralConst:
        return is_float ? (u64(operand.code) << 32) : u64(operand.code);
    case OperandField::ConstFloatPos_1_0:
        return std::bit_cast<u64>(1.0);
    case OperandField::ConstFloatPos_0_5:
        return std::bit_cast<u64>(0.5);
    case OperandField::ConstFloatPos_2_0:
        return std::bit_cast<u64>(2.0);
    case OperandField::ConstFloatPos_4_0:
        return std::bit_cast<u64>(4.0);
    case OperandField::ConstFloatNeg_0_5:
        return std::bit_cast<u64>(-0.5);
    case OperandField::ConstFloatNeg_1_0:
        return std::bit_cast<u64>(-1.0);
    case OperandField::ConstFloatNeg_2_0:
        return std::bit_cast<u64>(-2.0);
    case OperandField::ConstFloatNeg_4_0:
        return std::bit_cast<u64>(-4.0);
    default:
        return std::nullopt;
    }
}

} // namespace

u32 Emitter::ReadRaw(const GcnV2::InstOperand& operand, u32 bits) {
    if (bits == 64) {
        const bool is_float = operand.type == GcnV2::ScalarType::Float64 ||
                              operand.type == GcnV2::ScalarType::Float32;
        if (const auto constant = ConstantBits64(operand, is_float)) {
            return ConvertConst(Type::B64, *constant);
        }
        switch (operand.field) {
        case OperandField::ScalarGPR: {
            const u32 lo_var = VariableId(VarKind::Sgpr, operand.code);
            const u32 hi_var = VariableId(VarKind::Sgpr, operand.code + 1);
            if (lo_var == NoVar || hi_var == NoVar) {
                return program.Undef(Type::B64, true);
            }
            const u32 lo = ValueOfVar(lo_var);
            const u32 hi = ValueOfVar(hi_var);
            return Emit(Op::Make64, Type::B64, true, {lo, hi});
        }
        case OperandField::VectorGPR: {
            const u32 lo_var = VariableId(VarKind::Vgpr, operand.code);
            const u32 hi_var = VariableId(VarKind::Vgpr, operand.code + 1);
            if (lo_var == NoVar || hi_var == NoVar) {
                return program.Undef(Type::B64, false);
            }
            const u32 lo = ValueOfVar(lo_var);
            const u32 hi = ValueOfVar(hi_var);
            return Emit(Op::Make64, Type::B64, false, {lo, hi});
        }
        case OperandField::VccLo:
            return ValueOfVar(VariableId(VarKind::Vcc, 0));
        case OperandField::ExecLo:
            return ValueOfVar(VariableId(VarKind::Exec, 0));
        default:
            return program.Undef(Type::B64, false);
        }
    }

    if (const auto constant = ConstantBits32(operand)) {
        return ConvertConst(Type::B32, *constant);
    }
    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const u32 var = VariableId(VarKind::Sgpr, operand.code);
        return var == NoVar ? program.Undef(Type::B32, true) : ValueOfVar(var);
    }
    case OperandField::VectorGPR: {
        const u32 var = VariableId(VarKind::Vgpr, operand.code);
        return var == NoVar ? program.Undef(Type::B32, false) : ValueOfVar(var);
    }
    case OperandField::VccLo:
        return Emit(Op::Lo32, Type::B32, true,
                    {ValueOfVar(VariableId(VarKind::Vcc, 0))});
    case OperandField::VccHi:
        return Emit(Op::Hi32, Type::B32, true,
                    {ValueOfVar(VariableId(VarKind::Vcc, 0))});
    case OperandField::ExecLo:
        return Emit(Op::Lo32, Type::B32, true,
                    {ValueOfVar(VariableId(VarKind::Exec, 0))});
    case OperandField::ExecHi:
        return Emit(Op::Hi32, Type::B32, true,
                    {ValueOfVar(VariableId(VarKind::Exec, 0))});
    case OperandField::M0:
        return ValueOfVar(VariableId(VarKind::M0, 0));
    case OperandField::Scc:
        return ValueOfVar(VariableId(VarKind::Scc, 0));
    case OperandField::VccZ: {
        const u32 vcc = ValueOfVar(VariableId(VarKind::Vcc, 0));
        const u32 zero = Const64(0);
        return Emit(Op::ICmp, Type::U1, true, {vcc, zero}, u32(IntCond::Eq));
    }
    case OperandField::ExecZ: {
        const u32 exec = ValueOfVar(VariableId(VarKind::Exec, 0));
        const u32 zero = Const64(0);
        return Emit(Op::ICmp, Type::U1, true, {exec, zero}, u32(IntCond::Eq));
    }
    case OperandField::LdsDirect:
        return Const32(0);
    default:
        return program.Undef(Type::B32, false);
    }
}

u32 Emitter::ReadOperand(const GcnV2::InstOperand& operand, Type want) {
    const u32 bits = BitWidth(want) > 32 ? 64 : 32;
    u32 value = ReadRaw(operand, bits);

    // SDWA byte/word selection is a bit-field extract; SEXT sign-extends the selected field.
    if (operand.sdwa_sel != GcnV2::SdwaSelector::Invalid && bits == 32) {
        u32 offset = 0;
        u32 count = 32;
        switch (operand.sdwa_sel) {
        case GcnV2::SdwaSelector::Byte0:
        case GcnV2::SdwaSelector::Byte1:
        case GcnV2::SdwaSelector::Byte2:
        case GcnV2::SdwaSelector::Byte3:
            offset = 8 * u32(operand.sdwa_sel);
            count = 8;
            break;
        case GcnV2::SdwaSelector::Word0:
        case GcnV2::SdwaSelector::Word1:
            offset = 16 * (u32(operand.sdwa_sel) - 4);
            count = 16;
            break;
        default:
            break;
        }
        if (count != 32) {
            value = Emit(Op::Bfe, Type::B32, program.Value(value).uniform,
                         {value, Const32(offset), Const32(count)},
                         0, operand.input_modifier.sext ? FlagSigned : 0);
        }
    }

    if (IsFloat(want)) {
        // The register may hold an integer's bits (a bit-preserving MOV kept its natural type);
        // the float modifiers need a value of the float type they are emitted with.
        value = EnsureType(value, want);
        if (operand.input_modifier.abs) {
            value = Emit(Op::FAbs, want, program.Value(value).uniform, {value});
        }
        if (operand.input_modifier.neg) {
            value = Emit(Op::FNeg, want, program.Value(value).uniform, {value});
        }
    } else if (bits == 64) {
        // The abs/neg masks below are 64-bit integer operations: the raw value may still carry a
        // float type from the register's last write.
        value = EnsureType(value, Type::B64);
        if (operand.input_modifier.abs) {
            const u32 mask = Const64(0x7fffffffffffffffull);
            value = Emit(Op::And, Type::B64, program.Value(value).uniform, {value, mask});
        }
        if (operand.input_modifier.neg) {
            const u32 sign = Const64(0x8000000000000000ull);
            value = Emit(Op::Xor, Type::B64, program.Value(value).uniform, {value, sign});
        }
    } else {
        value = EnsureType(value, Type::B32);
        if (operand.input_modifier.abs) {
            const u32 mask = Const32(0x7fffffffu);
            value = Emit(Op::And, Type::B32, program.Value(value).uniform, {value, mask});
        }
        if (operand.input_modifier.neg) {
            const u32 sign = Const32(0x80000000u);
            value = Emit(Op::Xor, Type::B32, program.Value(value).uniform, {value, sign});
        }
    }
    return EnsureType(value, want);
}

u32 Emitter::ReadSrc(const GcnV2::Inst& inst, u32 index, Type want) {
    if (index >= inst.src_count || index >= GcnV2::MaxSrcCount ||
        inst.src[index].field == OperandField::Undefined) {
        return program.Undef(want, false);
    }
    return ReadOperand(inst.src[index], want);
}

} // namespace GcnV2::Ir
