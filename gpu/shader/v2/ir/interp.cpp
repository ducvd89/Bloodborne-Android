// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/interp.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

namespace GcnV2::Ir {

namespace {

u64 MaskOf(Type type) {
    switch (BitWidth(type)) {
    case 1:
        return 1;
    case 16:
        return 0xffff;
    case 32:
        return 0xffffffffull;
    case 64:
        return ~u64{0};
    default:
        return 0;
    }
}

f32 AsF32(u64 bits) {
    const u32 raw = u32(bits);
    f32 value;
    std::memcpy(&value, &raw, sizeof(value));
    return value;
}

f64 AsF64(u64 bits) {
    f64 value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

u64 F32Bits(f32 value) {
    u32 bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

u64 F64Bits(f64 value) {
    u64 bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}

u16 FloatToHalf(f32 value, bool round_zero) {
    const u32 bits = u32(F32Bits(value));
    const u32 sign = (bits >> 16) & 0x8000u;
    u32 exponent = (bits >> 23) & 0xffu;
    u32 mantissa = bits & 0x7fffffu;
    if (exponent == 0xff) {
        return u16(sign | 0x7c00u | (mantissa != 0 ? 0x200u : 0));
    }
    const s32 new_exponent = s32(exponent) - 127 + 15;
    if (new_exponent >= 0x1f) {
        return u16(sign | 0x7c00u);
    }
    if (new_exponent <= 0) {
        if (new_exponent < -10) {
            return u16(sign);
        }
        mantissa |= 0x800000u;
        const u32 shift = u32(14 - new_exponent);
        u32 rounded;
        if (round_zero) {
            rounded = mantissa >> shift;
        } else {
            const u32 halfway = 1u << (shift - 1);
            rounded = (mantissa + halfway - 1 + ((mantissa >> shift) & 1)) >> shift;
        }
        return u16(sign | rounded);
    }
    u32 rounded;
    if (round_zero) {
        rounded = mantissa >> 13;
    } else {
        rounded = (mantissa + 0x0fffu + ((mantissa >> 13) & 1)) >> 13;
        if (rounded == 0x400u) {
            rounded = 0;
            if (new_exponent + 1 >= 0x1f) {
                return u16(sign | 0x7c00u);
            }
            return u16(sign | (u32(new_exponent + 1) << 10));
        }
    }
    return u16(sign | (u32(new_exponent) << 10) | rounded);
}

f32 HalfToFloat(u16 half) {
    const u32 sign = u32(half & 0x8000u) << 16;
    u32 exponent = (half >> 10) & 0x1fu;
    u32 mantissa = half & 0x3ffu;
    u32 bits;
    if (exponent == 0) {
        if (mantissa == 0) {
            bits = sign;
        } else {
            s32 e = -1;
            do {
                ++e;
                mantissa <<= 1;
            } while ((mantissa & 0x400u) == 0);
            mantissa &= 0x3ffu;
            bits = sign | (u32(127 - 15 - e) << 23) | (mantissa << 13);
        }
    } else if (exponent == 0x1f) {
        bits = sign | 0x7f800000u | (mantissa << 13);
    } else {
        bits = sign | ((exponent + (127 - 15)) << 23) | (mantissa << 13);
    }
    f32 value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

s64 SignExtend(u64 value, u32 bits) {
    if (bits == 0) {
        return 0;
    }
    if (bits < 64) {
        value &= (u64{1} << bits) - 1;
        const u64 sign = u64{1} << (bits - 1);
        return s64((value ^ sign) - sign);
    }
    return s64(value);
}

u64 SignExtendBits(u64 value, u32 bits, u32 to_bits) {
    const s64 extended = SignExtend(value, bits);
    return to_bits == 64 ? u64(extended) : (u64(extended) & ((u64{1} << to_bits) - 1));
}

u32 ClassifyFloat(f32 value) {
    const u32 bits = u32(F32Bits(value));
    const bool sign = (bits >> 31) != 0;
    const u32 exponent = (bits >> 23) & 0xffu;
    const u32 mantissa = bits & 0x7fffffu;
    if (exponent == 0xff) {
        if (mantissa == 0) {
            return sign ? 1u << 2 : 1u << 9;
        }
        return mantissa & 0x400000u ? 1u << 1 : 1u << 0;
    }
    if (exponent == 0) {
        if (mantissa == 0) {
            return sign ? 1u << 5 : 1u << 6;
        }
        return sign ? 1u << 4 : 1u << 7;
    }
    return sign ? 1u << 3 : 1u << 8;
}

u32 ClassifyFloat64(f64 value) {
    const u64 bits = F64Bits(value);
    const bool sign = (bits >> 63) != 0;
    const u32 exponent = u32((bits >> 52) & 0x7ffu);
    const u64 mantissa = bits & 0xfffffffffffffull;
    if (exponent == 0x7ff) {
        if (mantissa == 0) {
            return sign ? 1u << 2 : 1u << 9;
        }
        return (mantissa & 0x8000000000000ull) != 0 ? 1u << 1 : 1u << 0;
    }
    if (exponent == 0) {
        if (mantissa == 0) {
            return sign ? 1u << 5 : 1u << 6;
        }
        return sign ? 1u << 4 : 1u << 7;
    }
    return sign ? 1u << 3 : 1u << 8;
}

f32 FMinVal(f32 a, f32 b) {
    if (std::isnan(a)) {
        return b;
    }
    if (std::isnan(b)) {
        return a;
    }
    return std::fmin(a, b);
}

f32 FMaxVal(f32 a, f32 b) {
    if (std::isnan(a)) {
        return b;
    }
    if (std::isnan(b)) {
        return a;
    }
    return std::fmax(a, b);
}

f32 FMed3(f32 a, f32 b, f32 c) {
    return FMaxVal(FMinVal(a, b), FMinVal(FMaxVal(a, b), c));
}

} // namespace

bool Interpreter::RunBlock(u32 ir_block, MachineState& state, std::string* error) {
    if (ir_block >= program.blocks.size()) {
        if (error != nullptr) {
            *error = "block out of range";
        }
        return false;
    }
    const Block& block = program.blocks[ir_block];
    if (!block.phis.empty()) {
        if (error != nullptr) {
            *error = "phi block cannot be interpreted by the ALU checker";
        }
        return false;
    }
    values.assign(program.values.size(), LaneValue{});
    u64 live_exec = state.exec;
    for (u32 id = 0; id < program.values.size(); ++id) {
        const ValueInfo& info = program.values[id];
        if (info.kind != ValueKind::Entry) {
            continue;
        }
        LaneValue& value = values[id];
        if (info.var == NoVar) {
            value.lanes.fill(info.entry_bits & MaskOf(info.type));
            continue;
        }
        const VarRef var = VariableOf(info.var);
        u64 bits = 0;
        switch (var.kind) {
        case VarKind::Sgpr:
            bits = state.sgpr[var.index];
            break;
        case VarKind::Vgpr:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                value.lanes[lane] = state.vgpr[var.index][lane];
            }
            continue;
        case VarKind::Vcc:
            bits = state.vcc;
            break;
        case VarKind::Exec:
            bits = state.exec;
            break;
        case VarKind::Scc:
            bits = state.scc ? 1 : 0;
            break;
        case VarKind::M0:
            bits = state.m0;
            break;
        }
        value.lanes.fill(bits & MaskOf(info.type));
    }

    for (const Inst& inst : block.insts) {
        if (inst.result == NoValue) {
            continue;
        }
        LaneValue result;
        const auto args = program.Args(inst);
        const auto arg = [&](u32 index) {
            return index < args.size() ? args[index] : NoValue;
        };
        const auto get = [&](u32 index, u32 lane) -> u64 {
            return arg(index) == NoValue ? 0 : values[arg(index)].lanes[lane];
        };
        const auto get_bits = [&](u32 index, u32 lane, u32 bits) -> u64 {
            return get(index, lane) & (bits == 64 ? ~u64{0} : ((u64{1} << bits) - 1));
        };
        const Type type = inst.type;
        const Type from_type = args.empty() ? Type::B32 : program.values[arg(0)].type;

        switch (inst.op) {
        case Op::Undef:
        case Op::Opaque:
        case Op::Nop:
        case Op::LaneRegionBegin: // the interpreter runs every lane; the merges select
        case Op::LaneRegionEnd:
        case Op::Demote:
            result.lanes.fill(0);
            break;
        case Op::Const:
            result.lanes.fill(inst.imm & MaskOf(type));
            break;
        case Op::Copy:
        case Op::Bitcast:
            result.lanes = values[arg(0)].lanes;
            for (u64& lane : result.lanes) {
                lane &= MaskOf(type);
            }
            break;
        case Op::Make64:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = get_bits(0, lane, 32) | (get_bits(1, lane, 32) << 32);
            }
            break;
        case Op::Lo32:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = get_bits(0, lane, 64) & 0xffffffffull;
            }
            break;
        case Op::Hi32:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = get_bits(0, lane, 64) >> 32;
            }
            break;
        case Op::ZeroExtend:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = get_bits(0, lane, BitWidth(from_type)) & MaskOf(type);
            }
            break;
        case Op::SignExtend:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = SignExtendBits(get(0, lane), BitWidth(from_type),
                                                    BitWidth(type));
            }
            break;
        case Op::IAdd:
        case Op::ISub:
        case Op::IMul: {
            const bool wide = BitWidth(type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get_bits(0, lane, wide ? 64 : 32);
                const u64 b = get_bits(1, lane, wide ? 64 : 32);
                const u64 v = inst.op == Op::IAdd   ? a + b
                              : inst.op == Op::ISub ? a - b
                                                    : a * b;
                result.lanes[lane] = v & MaskOf(type);
            }
            break;
        }
        case Op::IMulHi:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = inst.flags & FlagSigned
                                  ? u64(s64(s32(get_bits(0, lane, 32))))
                                  : get_bits(0, lane, 32);
                const u64 b = inst.flags & FlagSigned
                                  ? u64(s64(s32(get_bits(1, lane, 32))))
                                  : get_bits(1, lane, 32);
                result.lanes[lane] = (a * b) >> 32;
            }
            break;
        case Op::IMin:
        case Op::IMax: {
            const bool sign = (inst.flags & FlagSigned) != 0;
            const bool wide = BitWidth(type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get_bits(0, lane, wide ? 64 : 32);
                const u64 b = get_bits(1, lane, wide ? 64 : 32);
                bool take_a;
                if (sign) {
                    const s64 sa = wide ? s64(a) : s64(s32(a));
                    const s64 sb = wide ? s64(b) : s64(s32(b));
                    take_a = inst.op == Op::IMin ? sa <= sb : sa >= sb;
                } else {
                    take_a = inst.op == Op::IMin ? a <= b : a >= b;
                }
                result.lanes[lane] = take_a ? a : b;
            }
            break;
        }
        case Op::IAbs:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 raw = get_bits(0, lane, BitWidth(type));
                if (BitWidth(type) == 64) {
                    const s64 v = s64(raw);
                    result.lanes[lane] = u64(v < 0 ? -v : v);
                } else {
                    const s32 v = s32(raw);
                    result.lanes[lane] = u32(v < 0 ? -v : v);
                }
            }
            break;
        case Op::INeg:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = (~get_bits(0, lane, BitWidth(type)) + 1) & MaskOf(type);
            }
            break;
        case Op::FAdd:
        case Op::FSub:
        case Op::FMul:
        case Op::FFma:
        case Op::FMin:
        case Op::FMax:
        case Op::FMin3:
        case Op::FMax3:
        case Op::FMed3:
        case Op::FNeg:
        case Op::FAbs:
        case Op::FFloor:
        case Op::FCeil:
        case Op::FTrunc:
        case Op::FRndNe:
        case Op::FFract:
        case Op::FExp2:
        case Op::FLog2:
        case Op::FRcp:
        case Op::FRsqrt:
        case Op::FSqrt:
        case Op::FSin:
        case Op::FCos:
        case Op::FLdexp:
        case Op::FConvert: {
            const bool wide = BitWidth(type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                if (inst.op == Op::FConvert) {
                    f64 value;
                    if (from_type == Type::F16) {
                        value = HalfToFloat(u16(get(0, lane)));
                    } else if (BitWidth(from_type) == 32) {
                        value = AsF32(get(0, lane));
                    } else {
                        value = AsF64(get(0, lane));
                    }
                    result.lanes[lane] = wide ? F64Bits(value) : F32Bits(f32(value));
                    continue;
                }
                if (wide) {
                    const f64 a = AsF64(get(0, lane));
                    f64 v = 0;
                    switch (inst.op) {
                    case Op::FAdd:
                        v = a + AsF64(get(1, lane));
                        break;
                    case Op::FSub:
                        v = a - AsF64(get(1, lane));
                        break;
                    case Op::FMul:
                        v = a * AsF64(get(1, lane));
                        break;
                    case Op::FFma:
                        v = std::fma(a, AsF64(get(1, lane)), AsF64(get(2, lane)));
                        break;
                    case Op::FMin:
                        v = std::fmin(a, AsF64(get(1, lane)));
                        break;
                    case Op::FMax:
                        v = std::fmax(a, AsF64(get(1, lane)));
                        break;
                    case Op::FNeg:
                        v = -a;
                        break;
                    case Op::FAbs:
                        v = std::fabs(a);
                        break;
                    case Op::FFloor:
                        v = std::floor(a);
                        break;
                    case Op::FCeil:
                        v = std::ceil(a);
                        break;
                    case Op::FTrunc:
                        v = std::trunc(a);
                        break;
                    case Op::FRndNe:
                        v = std::nearbyint(a);
                        break;
                    case Op::FFract:
                        v = a - std::floor(a);
                        break;
                    case Op::FExp2:
                        v = std::exp2(a);
                        break;
                    case Op::FLog2:
                        v = std::log2(a);
                        break;
                    case Op::FRcp:
                        v = 1.0 / a;
                        break;
                    case Op::FRsqrt:
                        v = 1.0 / std::sqrt(a);
                        break;
                    case Op::FSqrt:
                        v = std::sqrt(a);
                        break;
                    case Op::FLdexp:
                        v = std::ldexp(a, s32(get(1, lane)));
                        break;
                    default:
                        break;
                    }
                    result.lanes[lane] = F64Bits(v);
                } else {
                    const f32 a = AsF32(get(0, lane));
                    f32 v = 0;
                    switch (inst.op) {
                    case Op::FAdd:
                        v = a + AsF32(get(1, lane));
                        break;
                    case Op::FSub:
                        v = a - AsF32(get(1, lane));
                        break;
                    case Op::FMul:
                        v = a * AsF32(get(1, lane));
                        break;
                    case Op::FFma:
                        v = std::fma(a, AsF32(get(1, lane)), AsF32(get(2, lane)));
                        break;
                    case Op::FMin:
                        v = FMinVal(a, AsF32(get(1, lane)));
                        break;
                    case Op::FMax:
                        v = FMaxVal(a, AsF32(get(1, lane)));
                        break;
                    case Op::FMin3:
                        v = std::fmin(std::fmin(a, AsF32(get(1, lane))), AsF32(get(2, lane)));
                        break;
                    case Op::FMax3:
                        v = std::fmax(std::fmax(a, AsF32(get(1, lane))), AsF32(get(2, lane)));
                        break;
                    case Op::FMed3:
                        v = FMed3(a, AsF32(get(1, lane)), AsF32(get(2, lane)));
                        break;
                    case Op::FNeg:
                        v = -a;
                        break;
                    case Op::FAbs:
                        v = std::fabs(a);
                        break;
                    case Op::FFloor:
                        v = std::floor(a);
                        break;
                    case Op::FCeil:
                        v = std::ceil(a);
                        break;
                    case Op::FTrunc:
                        v = std::trunc(a);
                        break;
                    case Op::FRndNe:
                        v = std::nearbyint(a);
                        break;
                    case Op::FFract:
                        v = a - std::floor(a);
                        break;
                    case Op::FExp2:
                        v = std::exp2(a);
                        break;
                    case Op::FLog2:
                        v = std::log2(a);
                        break;
                    case Op::FRcp:
                        v = 1.0f / a;
                        break;
                    case Op::FRsqrt:
                        v = 1.0f / std::sqrt(a);
                        break;
                    case Op::FSqrt:
                        v = std::sqrt(a);
                        break;
                    case Op::FSin:
                        // V_SIN/V_COS take revolutions, as the old frontend's emitter does.
                        v = std::sin(6.28318548f * a);
                        break;
                    case Op::FCos:
                        v = std::cos(6.28318548f * a);
                        break;
                    case Op::FLdexp:
                        v = std::ldexp(a, s32(get(1, lane)));
                        break;
                    default:
                        break;
                    }
                    result.lanes[lane] = F32Bits(v);
                }
            }
            break;
        }
        case Op::FIsNan:
        case Op::FIsInf:
        case Op::FPClass:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const bool wide = BitWidth(from_type) == 64;
                const f64 value = wide ? AsF64(get(0, lane)) : f64(AsF32(get(0, lane)));
                if (inst.op == Op::FIsNan) {
                    result.lanes[lane] = std::isnan(value) ? 1 : 0;
                } else if (inst.op == Op::FIsInf) {
                    result.lanes[lane] = std::isinf(value) ? 1 : 0;
                } else {
                    result.lanes[lane] =
                        wide ? ClassifyFloat64(AsF64(get(0, lane)))
                             : ClassifyFloat(AsF32(get(0, lane)));
                }
            }
            break;
        case Op::FCmp:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const bool wide = BitWidth(from_type) == 64;
                const f64 a = wide ? AsF64(get(0, lane)) : f64(AsF32(get(0, lane)));
                const f64 b = wide ? AsF64(get(1, lane)) : f64(AsF32(get(1, lane)));
                const bool nan = std::isnan(a) || std::isnan(b);
                bool v = false;
                switch (FpCond(inst.imm)) {
                case FpCond::F:
                    v = false;
                    break;
                case FpCond::Lt:
                    v = !nan && a < b;
                    break;
                case FpCond::Eq:
                    v = !nan && a == b;
                    break;
                case FpCond::Le:
                    v = !nan && a <= b;
                    break;
                case FpCond::Gt:
                    v = !nan && a > b;
                    break;
                case FpCond::Lg:
                    v = !nan && a != b;
                    break;
                case FpCond::Ge:
                    v = !nan && a >= b;
                    break;
                case FpCond::O:
                    v = !nan;
                    break;
                case FpCond::U:
                    v = nan;
                    break;
                case FpCond::Tru:
                    v = true;
                    break;
                case FpCond::Nlt:
                    v = nan || !(a < b);
                    break;
                case FpCond::Nle:
                    v = nan || !(a <= b);
                    break;
                case FpCond::Ngt:
                    v = nan || !(a > b);
                    break;
                case FpCond::Nge:
                    v = nan || !(a >= b);
                    break;
                case FpCond::Nlg:
                    v = nan || !(a != b);
                    break;
                }
                result.lanes[lane] = v ? 1 : 0;
            }
            break;
        case Op::ICmp: {
            const bool sign = (inst.flags & FlagSigned) != 0;
            const bool wide = BitWidth(from_type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get_bits(0, lane, wide ? 64 : 32);
                const u64 b = get_bits(1, lane, wide ? 64 : 32);
                bool v = false;
                if (sign) {
                    const s64 sa = wide ? s64(a) : s64(s32(a));
                    const s64 sb = wide ? s64(b) : s64(s32(b));
                    switch (IntCond(inst.imm)) {
                    case IntCond::Eq:
                        v = sa == sb;
                        break;
                    case IntCond::Ne:
                        v = sa != sb;
                        break;
                    case IntCond::Lt:
                        v = sa < sb;
                        break;
                    case IntCond::Le:
                        v = sa <= sb;
                        break;
                    case IntCond::Gt:
                        v = sa > sb;
                        break;
                    case IntCond::Ge:
                        v = sa >= sb;
                        break;
                    case IntCond::F:
                        v = false;
                        break;
                    case IntCond::Tru:
                        v = true;
                        break;
                    }
                } else {
                    switch (IntCond(inst.imm)) {
                    case IntCond::Eq:
                        v = a == b;
                        break;
                    case IntCond::Ne:
                        v = a != b;
                        break;
                    case IntCond::Lt:
                        v = a < b;
                        break;
                    case IntCond::Le:
                        v = a <= b;
                        break;
                    case IntCond::Gt:
                        v = a > b;
                        break;
                    case IntCond::Ge:
                        v = a >= b;
                        break;
                    case IntCond::F:
                        v = false;
                        break;
                    case IntCond::Tru:
                        v = true;
                        break;
                    }
                }
                result.lanes[lane] = v ? 1 : 0;
            }
            break;
        }
        case Op::And:
        case Op::Or:
        case Op::Xor:
        case Op::Not:
        case Op::Shl:
        case Op::ShrL:
        case Op::ShrA: {
            const u32 bits = BitWidth(type) == 64 ? 64 : 32;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get_bits(0, lane, bits);
                const u64 b = args.size() > 1 ? get_bits(1, lane, bits) : 0;
                u64 v = 0;
                switch (inst.op) {
                case Op::And:
                    v = a & b;
                    break;
                case Op::Or:
                    v = a | b;
                    break;
                case Op::Xor:
                    v = a ^ b;
                    break;
                case Op::Not:
                    v = ~a;
                    break;
                case Op::Shl:
                    v = a << (b & (bits - 1));
                    break;
                case Op::ShrL:
                    v = a >> (b & (bits - 1));
                    break;
                case Op::ShrA:
                    v = bits == 64 ? u64(s64(a) >> (b & 63)) : u32(s32(a) >> (b & 31));
                    break;
                default:
                    break;
                }
                result.lanes[lane] = v & MaskOf(type);
            }
            break;
        }
        case Op::BitReverse:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u32 bits = BitWidth(type) == 64 ? 64 : 32;
                u64 v = 0;
                const u64 a = get(0, lane);
                for (u32 i = 0; i < bits; ++i) {
                    v = (v << 1) | ((a >> i) & 1);
                }
                result.lanes[lane] = v;
            }
            break;
        case Op::BitCount:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = u32(std::popcount(get(0, lane)));
            }
            break;
        case Op::FindLsb:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get(0, lane);
                result.lanes[lane] = a == 0 ? 0xffffffffu : u32(std::countr_zero(a));
            }
            break;
        case Op::FindMsb:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get(0, lane);
                result.lanes[lane] = a == 0 ? 0xffffffffu : u32(63 - std::countl_zero(a));
            }
            break;
        case Op::FindSMsb:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u32 bits = BitWidth(from_type) == 64 ? 64 : 32;
                const u64 a = get(0, lane);
                const u64 sign_bit = (a >> (bits - 1)) & 1;
                u32 index = 0xffffffffu;
                for (u32 i = 1; i <= bits; ++i) {
                    const u32 bit = bits - i;
                    if (((a >> bit) & 1) != sign_bit) {
                        index = bit;
                        break;
                    }
                }
                result.lanes[lane] = index;
            }
            break;
        case Op::Bfe:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u32 bits = BitWidth(type) == 64 ? 64 : 32;
                const u32 offset = u32(get(1, lane)) & (bits - 1);
                u32 count = u32(get(2, lane)) & (bits - 1);
                if (count == 0) {
                    result.lanes[lane] = 0;
                    continue;
                }
                const u64 v = get(0, lane) >> offset;
                result.lanes[lane] = (inst.flags & FlagSigned) ? SignExtendBits(v, count, bits)
                                                                : (v & ((u64{1} << count) - 1));
            }
            break;
        case Op::Bfi:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u32 bits = BitWidth(type) == 64 ? 64 : 32;
                const u64 base = get(0, lane);
                const u64 insert = get(1, lane);
                const u32 offset = u32(get(2, lane)) & (bits - 1);
                u32 count = u32(get(3, lane)) & (bits - 1);
                const u64 mask = count == 0 ? 0 : (((u64{1} << count) - 1) << offset);
                result.lanes[lane] = (base & ~mask) | ((insert << offset) & mask);
            }
            break;
        case Op::Bfm:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u32 bits = BitWidth(type) == 64 ? 64 : 32;
                const u32 width = u32(get(0, lane)) & (bits - 1);
                const u32 offset = u32(get(1, lane)) & (bits - 1);
                const u64 mask = width == 0 ? 0 : ((u64{1} << width) - 1);
                result.lanes[lane] = mask << offset;
            }
            break;
        case Op::AlignBit:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 high = get_bits(0, lane, 32);
                const u64 low = get_bits(1, lane, 32);
                const u32 shift = u32(get(2, lane)) & 31;
                result.lanes[lane] = ((high << 32) | low) >> shift;
            }
            break;
        case Op::AlignByte:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 high = get_bits(0, lane, 32);
                const u64 low = get_bits(1, lane, 32);
                const u32 shift = (u32(get(2, lane)) & 3) * 8;
                result.lanes[lane] = ((high << 32) | low) >> shift;
            }
            break;
        case Op::SadU32:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const u64 a = get_bits(0, lane, 32);
                const u64 b = get_bits(1, lane, 32);
                result.lanes[lane] = (a > b ? a - b : b - a) + get_bits(2, lane, 32);
            }
            break;
        case Op::Select:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = get(0, lane) != 0 ? get(1, lane) : get(2, lane);
            }
            break;
        case Op::LaneSelect: {
            const u64 mask = values[arg(0)].lanes[0];
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = ((mask >> lane) & 1) != 0 ? get(1, lane) : get(2, lane);
            }
            break;
        }
        case Op::LaneMask: {
            const u64 mask = values[arg(0)].lanes[0];
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = (mask >> lane) & 1;
            }
            break;
        }
        case Op::Ballot: {
            u64 mask = 0;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                if (get(0, lane) != 0) {
                    mask |= u64{1} << lane;
                }
            }
            result.lanes.fill(mask);
            break;
        }
        case Op::QuadMask: {
            u64 mask = values[arg(0)].lanes[0];
            u64 expanded = 0;
            for (u32 group = 0; group < WaveLanes; group += 4) {
                if ((mask & (0xfull << group)) != 0) {
                    expanded |= 0xfull << group;
                }
            }
            result.lanes.fill(expanded);
            break;
        }
        case Op::Mbcnt:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const bool high = (inst.flags & FlagHigh) != 0;
                const u32 lane_in_half = lane & 31;
                const u32 below = lane_in_half == 0 ? 0 : ((u32{1} << lane_in_half) - 1);
                // LO counts the low 32 bits of the mask for every lane (for lanes 32..63 all
                // 32 bits are below the lane); HI counts lanes 32..63 and gives only the addend
                // below. This is the two-instruction lane-index idiom of the old frontend.
                const u32 mask = high ? (lane >= 32 ? below : 0)
                                      : (lane >= 32 ? ~u32{0} : below);
                const u32 bits = u32(get(1, lane)) & mask;
                result.lanes[lane] = u32(get(0, lane)) + u32(std::popcount(bits));
            }
            break;
        case Op::ReadLane: {
            const u32 lane = u32(values[arg(1)].lanes[0] & 63);
            result.lanes.fill(values[arg(0)].lanes[lane]);
            break;
        }
        case Op::ReadFirstLane: {
            const u64 exec = live_exec;
            u32 lane = 0;
            while (lane < WaveLanes && (exec & (u64{1} << lane)) == 0) {
                ++lane;
            }
            if (lane == WaveLanes) {
                lane = 0;
            }
            result.lanes.fill(values[arg(0)].lanes[lane]);
            break;
        }
        case Op::WriteLane: {
            const u32 lane = u32(values[arg(2)].lanes[0] & 63);
            result.lanes = values[arg(0)].lanes;
            result.lanes[lane] = values[arg(1)].lanes[0];
            break;
        }
        case Op::CvtFToI:
        case Op::CvtFToU: {
            const bool wide = BitWidth(type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const bool src_wide = BitWidth(from_type) == 64;
                const f64 value = src_wide ? AsF64(get(0, lane)) : f64(AsF32(get(0, lane)));
                if (inst.op == Op::CvtFToI) {
                    if (std::isnan(value)) {
                        result.lanes[lane] = 0;
                    } else if (wide) {
                        const f64 clamped = std::clamp(value, f64(std::numeric_limits<s64>::min()),
                                                       f64(std::numeric_limits<s64>::max()));
                        result.lanes[lane] = u64(s64(clamped));
                    } else {
                        const f64 clamped = std::clamp(value, f64(std::numeric_limits<s32>::min()),
                                                       f64(std::numeric_limits<s32>::max()));
                        result.lanes[lane] = u32(s32(clamped));
                    }
                } else {
                    if (std::isnan(value) || value <= 0) {
                        result.lanes[lane] = 0;
                    } else if (wide) {
                        const f64 clamped = std::min(value, f64(std::numeric_limits<u64>::max()));
                        result.lanes[lane] = u64(clamped);
                    } else {
                        const f64 clamped = std::min(value, f64(std::numeric_limits<u32>::max()));
                        result.lanes[lane] = u32(clamped);
                    }
                }
            }
            break;
        }
        case Op::CvtIToF:
        case Op::CvtUToF: {
            const bool wide = BitWidth(type) == 64;
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const bool src_wide = BitWidth(from_type) == 64;
                const u64 raw = get_bits(0, lane, src_wide ? 64 : 32);
                const f64 value = inst.op == Op::CvtIToF
                                      ? f64(src_wide ? s64(raw) : s64(s32(raw)))
                                      : f64(src_wide ? raw : u64(u32(raw)));
                result.lanes[lane] = wide ? F64Bits(value) : F32Bits(f32(value));
            }
            break;
        }
        case Op::F32ToF16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] =
                    FloatToHalf(AsF32(get(0, lane)), (inst.flags & FlagRoundZero) != 0);
            }
            break;
        case Op::F16ToF32:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = F32Bits(HalfToFloat(u16(get(0, lane))));
            }
            break;
        case Op::Pack2xF16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = u32(FloatToHalf(AsF32(get(0, lane)), true)) |
                                     (u32(FloatToHalf(AsF32(get(1, lane)), true)) << 16);
            }
            break;
        case Op::UnpackF16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = (get(0, lane) >> ((inst.flags & FlagHigh) != 0 ? 16 : 0)) &
                                     0xffff;
            }
            break;
        case Op::PackNormU16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const auto pack = [](f32 v) -> u32 {
                    // GLSL packUnorm2x16: clamp, scale by 65535 and round to nearest even
                    // (the default IEEE rounding of roundEven). NaN is not defined by the
                    // instruction; 0 keeps the interpreter deterministic.
                    if (std::isnan(v)) {
                        return 0;
                    }
                    v = std::clamp(v, 0.0f, 1.0f);
                    return u32(std::nearbyint(v * 65535.0f)) & 0xffff;
                };
                result.lanes[lane] = pack(AsF32(get(0, lane))) |
                                     (pack(AsF32(get(1, lane))) << 16);
            }
            break;
        case Op::PackNormI16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                const auto pack = [](f32 v) -> u32 {
                    // GLSL packSnorm2x16 scales by 32767 for both signs (not -32768).
                    if (std::isnan(v)) {
                        return 0;
                    }
                    v = std::clamp(v, -1.0f, 1.0f);
                    return u32(s32(std::nearbyint(v * 32767.0f))) & 0xffff;
                };
                result.lanes[lane] = pack(AsF32(get(0, lane))) |
                                     (pack(AsF32(get(1, lane))) << 16);
            }
            break;
        case Op::PackU16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                result.lanes[lane] = (get(0, lane) & 0xffff) | ((get(1, lane) & 0xffff) << 16);
            }
            break;
        case Op::PackI16:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                // V_CVT_PK_I16_I32 keeps the low 16 bits of each dword; the old backend packs
                // the fields and does not clamp them to the signed range.
                const auto pack = [](u64 v) -> u32 { return u32(v) & 0xffff; };
                result.lanes[lane] = pack(get(0, lane)) | (pack(get(1, lane)) << 16);
            }
            break;
        case Op::PackU8:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                f32 v = AsF32(get(0, lane));
                if (std::isnan(v)) {
                    v = 0;
                }
                v = std::clamp(v, 0.0f, 255.0f);
                // V_CVT_PK_U8_F32 rounds to nearest even before the clamp to a byte
                // (vector_alu_ops.cpp); adding 0.5 rounded exact ties up instead.
                const u32 byte = u32(std::nearbyint(v));
                const u32 offset = (u32(get(1, lane)) & 3) * 8;
                const u32 old = u32(get(2, lane));
                result.lanes[lane] = (old & ~(0xffu << offset)) | (byte << offset);
            }
            break;
        default:
            result.lanes.fill(0);
            break;
        }
        values[inst.result] = result;
        if (program.values[inst.result].var == VariableId(VarKind::Exec, 0)) {
            live_exec = result.lanes[0];
        }
    }

    for (u32 id = 0; id < program.values.size(); ++id) {
        const ValueInfo& info = program.values[id];
        if (info.var == NoVar || info.kind == ValueKind::Entry) {
            continue;
        }
        const VarRef var = VariableOf(info.var);
        const LaneValue& value = values[id];
        switch (var.kind) {
        case VarKind::Sgpr:
            state.sgpr[var.index] = u32(value.lanes[0]);
            break;
        case VarKind::Vgpr:
            for (u32 lane = 0; lane < WaveLanes; ++lane) {
                state.vgpr[var.index][lane] = u32(value.lanes[lane]);
            }
            break;
        case VarKind::Vcc:
            state.vcc = value.lanes[0];
            break;
        case VarKind::Exec:
            state.exec = value.lanes[0];
            break;
        case VarKind::Scc:
            state.scc = (value.lanes[0] & 1) != 0;
            break;
        case VarKind::M0:
            state.m0 = u32(value.lanes[0]);
            break;
        }
    }
    return true;
}

} // namespace GcnV2::Ir
