// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include <bit>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

u32 Emitter::Emit(Op op, Type type, bool uniform, std::vector<u32> args, u32 imm, u32 flags,
                  u32 pc) {
    if (block == nullptr) {
        return NoValue;
    }
    return program.AddInst(*block, op, type, uniform, std::move(args), imm, flags, pc);
}

u32 Emitter::ConvertConst(Type type, u64 bits, bool uniform) {
    if (type == Type::B64 || type == Type::F64) {
        const u32 lo = Emit(Op::Const, Type::B32, uniform, {}, u32(bits));
        const u32 hi = Emit(Op::Const, Type::B32, uniform, {}, u32(bits >> 32));
        const u32 pair = Emit(Op::Make64, Type::B64, uniform, {lo, hi});
        return type == Type::F64 ? BitcastValue(pair, Type::F64) : pair;
    }
    return Emit(Op::Const, type, uniform, {}, u32(bits));
}

u32 Emitter::Const32(u32 bits, bool uniform) {
    return ConvertConst(Type::B32, bits, uniform);
}

u32 Emitter::Const64(u64 bits, bool uniform) {
    return ConvertConst(Type::B64, bits, uniform);
}

u32 Emitter::ConstF32(f32 value, bool uniform) {
    return ConvertConst(Type::F32, std::bit_cast<u32>(value), uniform);
}

u32 Emitter::ConstF64(f64 value, bool uniform) {
    return ConvertConst(Type::F64, std::bit_cast<u64>(value), uniform);
}

u32 Emitter::ConstF16(u16 bits, bool uniform) {
    return ConvertConst(Type::F16, bits, uniform);
}

u32 Emitter::ConstU1(bool value, bool uniform) {
    return ConvertConst(Type::U1, value ? 1 : 0, uniform);
}

u32 Emitter::BitcastValue(u32 value, Type want) {
    if (program.Value(value).type == want) {
        return value;
    }
    return Emit(Op::Bitcast, want, program.Value(value).uniform, {value});
}

u32 Emitter::ExtendValue(u32 value, Type want, bool sign) {
    if (program.Value(value).type == want) {
        return value;
    }
    return Emit(sign ? Op::SignExtend : Op::ZeroExtend, want, program.Value(value).uniform,
                {value});
}

u32 Emitter::EnsureType(u32 value, Type want) {
    const Type from = program.Value(value).type;
    if (from == want) {
        return value;
    }
    const u32 from_bits = BitWidth(from);
    const u32 want_bits = BitWidth(want);
    if (from_bits == want_bits) {
        return BitcastValue(value, want);
    }
    if (from_bits == 1 && want_bits > 1) {
        return ExtendValue(value, want, false);
    }
    if (from_bits < want_bits && !IsFloat(from)) {
        return ExtendValue(value, want, false);
    }
    if (want_bits == 32 && from_bits == 64) {
        return Emit(Op::Lo32, Type::B32, program.Value(value).uniform, {value});
    }
    if (want_bits == 16 && from_bits == 32) {
        // The low 16 bits of a register, used by the f16 conversions.
        return Emit(Op::Bitcast, Type::F16, program.Value(value).uniform, {value});
    }
    return BitcastValue(value, want);
}

} // namespace GcnV2::Ir
