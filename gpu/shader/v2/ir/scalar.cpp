// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: SOP1/SOP2/SOPC/SOPK. SCC is an explicit SSA variable; 64-bit
// scalar operations write two adjacent SGPR variables, and SAVEEXEC variants update EXEC and
// SCC as well as their explicit destination.
#include <string_view>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

void Emitter::TranslateScalar(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    const auto src = [&](u32 i, Type type) { return ReadSrc(inst, i, type); };
    const auto write = [&](u32 value) { WriteDst(inst, value); };
    const auto nonzero = [&](u32 value, Type type) {
        const u32 zero = type == Type::B64 ? Const64(0) : Const32(0);
        return Emit(Op::ICmp, Type::U1, true, {value, zero}, u32(IntCond::Ne));
    };
    const auto set_scc_nonzero = [&](u32 value, Type type) { SetScc(nonzero(value, type)); };
    const auto carry_value = [&]() { return EnsureType(Scc(), Type::B32); };
    const auto overflow = [&](u32 a, u32 b, u32 result, bool subtract) {
        const u32 shift = Const32(31);
        const u32 sign_a = Emit(Op::ShrL, Type::B32, true, {a, shift});
        const u32 sign_b = Emit(Op::ShrL, Type::B32, true, {b, shift});
        const u32 sign_r = Emit(Op::ShrL, Type::B32, true, {result, shift});
        const u32 different = Emit(Op::ICmp, Type::U1, true, {sign_a, sign_b},
                                   u32(IntCond::Ne));
        const u32 same = Emit(Op::ICmp, Type::U1, true, {sign_a, sign_b}, u32(IntCond::Eq));
        const u32 result_differs =
            Emit(Op::ICmp, Type::U1, true, {sign_a, sign_r}, u32(IntCond::Ne));
        return subtract ? Emit(Op::And, Type::U1, true, {different, result_differs})
                        : Emit(Op::And, Type::U1, true, {same, result_differs});
    };

    // SOP2 --------------------------------------------------------------------------------
    if (name == "S_ADD_U32") {
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        const u32 result = Emit(Op::IAdd, Type::B32, true, {a, b});
        write(result);
        SetScc(Emit(Op::ICmp, Type::U1, true, {result, a}, u32(IntCond::Lt)));
        return;
    }
    if (name == "S_SUB_U32") {
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        write(Emit(Op::ISub, Type::B32, true, {a, b}));
        SetScc(Emit(Op::ICmp, Type::U1, true, {b, a}, u32(IntCond::Gt)));
        return;
    }
    if (name == "S_ADD_I32" || name == "S_SUB_I32") {
        const bool subtract = name == "S_SUB_I32";
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        const u32 result = Emit(subtract ? Op::ISub : Op::IAdd, Type::B32, true, {a, b});
        write(result);
        SetScc(overflow(a, b, result, subtract));
        return;
    }
    if (name == "S_ADDC_U32") {
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        const u32 carry = carry_value();
        const u32 one = Const32(1);
        const u32 carry32 = Emit(Op::Select, Type::B32, true, {Scc(), one, Const32(0)});
        (void)carry;
        const u32 sum = Emit(Op::IAdd, Type::B32, true, {a, b});
        const u32 result = Emit(Op::IAdd, Type::B32, true, {sum, carry32});
        write(result);
        const u32 carry1 = Emit(Op::ICmp, Type::U1, true, {sum, a}, u32(IntCond::Lt));
        const u32 carry2 = Emit(Op::ICmp, Type::U1, true, {result, sum}, u32(IntCond::Lt));
        SetScc(Emit(Op::Or, Type::U1, true, {carry1, carry2}));
        return;
    }
    if (name == "S_SUBB_U32") {
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        const u32 borrow = carry_value();
        const u32 difference = Emit(Op::ISub, Type::B32, true, {a, b});
        const u32 result = Emit(Op::ISub, Type::B32, true, {difference, borrow});
        write(result);
        const u32 underflow = Emit(Op::ICmp, Type::U1, true, {b, a}, u32(IntCond::Gt));
        const u32 borrow2 = Emit(Op::ICmp, Type::U1, true, {borrow, difference},
                                 u32(IntCond::Gt));
        SetScc(Emit(Op::Or, Type::U1, true, {underflow, borrow2}));
        return;
    }
    if (name == "S_MIN_I32" || name == "S_MIN_U32" || name == "S_MAX_I32" ||
        name == "S_MAX_U32") {
        const bool is_min = name.starts_with("S_MIN");
        const bool is_signed = name.find("_I32") != std::string_view::npos;
        const u32 a = src(0, Type::B32);
        const u32 b = src(1, Type::B32);
        const u32 result = Emit(is_min ? Op::IMin : Op::IMax, Type::B32, true, {a, b}, 0,
                                is_signed ? FlagSigned : 0);
        write(result);
        SetScc(Emit(Op::ICmp, Type::U1, true, {result, a}, u32(IntCond::Eq)));
        return;
    }
    if (name == "S_CSELECT_B32") {
        write(Emit(Op::Select, Type::B32, true, {Scc(), src(0, Type::B32), src(1, Type::B32)}));
        return;
    }
    if (name == "S_CSELECT_B64") {
        write(Emit(Op::Select, Type::B64, true, {Scc(), src(0, Type::B64), src(1, Type::B64)}));
        return;
    }
    if (name == "S_AND_B32" || name == "S_ANDN2_B32" || name == "S_NAND_B32" ||
        name == "S_OR_B32" || name == "S_ORN2_B32" || name == "S_NOR_B32" ||
        name == "S_XOR_B32" || name == "S_XNOR_B32" || name == "S_AND_B64" ||
        name == "S_ANDN2_B64" || name == "S_NAND_B64" || name == "S_OR_B64" ||
        name == "S_ORN2_B64" || name == "S_NOR_B64" || name == "S_XOR_B64" ||
        name == "S_XNOR_B64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        u32 a = src(0, type);
        u32 b = src(1, type);
        if (name.find("ANDN2") != std::string_view::npos ||
            name.find("ORN2") != std::string_view::npos) {
            b = Emit(Op::Not, type, true, {b});
        }
        const bool is_or = name.find("_OR") != std::string_view::npos ||
                           name.find("ORN2") != std::string_view::npos ||
                           name.find("_NOR") != std::string_view::npos ||
                           name.find("XNOR") != std::string_view::npos;
        const bool is_xor = name.find("XOR") != std::string_view::npos;
        u32 result = Emit(is_or ? Op::Or : (is_xor ? Op::Xor : Op::And), type, true, {a, b});
        if (name.find("NAND") != std::string_view::npos ||
            name.find("NOR") != std::string_view::npos ||
            name.find("XNOR") != std::string_view::npos) {
            result = Emit(Op::Not, type, true, {result});
        }
        write(result);
        set_scc_nonzero(result, type);
        return;
    }
    if (name == "S_LSHL_B32" || name == "S_LSHR_B32" || name == "S_ASHR_I32" ||
        name == "S_LSHL_B64" || name == "S_LSHR_B64" || name == "S_ASHR_I64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        const u32 a = src(0, type);
        // The shift count is one 32-bit SGPR even for the _B64 forms; reading it as a 64-bit
        // pair produced a b64 amount that the SPIR-V emitter could only truncate illegally.
        const u32 amount = Emit(Op::And, Type::B32, true,
                                {src(1, Type::B32), wide ? Const32(0x3f) : Const32(0x1f)});
        const Op op = name.find("LSHL") != std::string_view::npos  ? Op::Shl
                      : name.find("ASHR") != std::string_view::npos ? Op::ShrA
                                                                    : Op::ShrL;
        const u32 result = Emit(op, type, true, {a, amount});
        write(result);
        set_scc_nonzero(result, type);
        return;
    }
    if (name == "S_BFM_B32") {
        const u32 width = Emit(Op::And, Type::B32, true, {src(0, Type::B32), Const32(0x1f)});
        const u32 offset = Emit(Op::And, Type::B32, true, {src(1, Type::B32), Const32(0x1f)});
        write(Emit(Op::Bfm, Type::B32, true, {width, offset}));
        return;
    }
    if (name == "S_MUL_I32") {
        write(Emit(Op::IMul, Type::B32, true, {src(0, Type::B32), src(1, Type::B32)}));
        return;
    }
    if (name == "S_BFE_U32" || name == "S_BFE_I32") {
        const u32 value = src(0, Type::B32);
        const u32 control = src(1, Type::B32);
        const u32 offset = Emit(Op::And, Type::B32, true, {control, Const32(0x1f)});
        const u32 count = Emit(Op::And, Type::B32, true,
                               {Emit(Op::ShrL, Type::B32, true, {control, Const32(16)}),
                                Const32(0x7f)});
        const u32 result = Emit(Op::Bfe, Type::B32, true, {value, offset, count}, 0,
                                name.ends_with("I32") ? FlagSigned : 0);
        write(result);
        set_scc_nonzero(result, Type::B32);
        return;
    }
    if (name == "S_ABSDIFF_I32") {
        const u32 difference = Emit(Op::ISub, Type::B32, true,
                                    {src(0, Type::B32), src(1, Type::B32)});
        const u32 result = Emit(Op::IAbs, Type::B32, true, {difference});
        write(result);
        set_scc_nonzero(result, Type::B32);
        return;
    }

    // SOPK --------------------------------------------------------------------------------
    if (name == "S_MOVK_I32" || name == "S_CMOVK_I32") {
        const u32 value = Const32(u32(s32(inst.control.sopk.simm)));
        write(name == "S_MOVK_I32"
                  ? value
                  : Emit(Op::Select, Type::B32, true, {Scc(), value, ReadDstOld(inst)}));
        return;
    }
    if (name.starts_with("S_CMPK_")) {
        const bool is_signed = name.find("_I32") != std::string_view::npos;
        // "S_CMPK_" (7) ... "_I32"/"_U32" (4); "S_CMP_" below has a one-character shorter
        // prefix, so the two conditions cannot share a slice.
        const std::string_view condition = name.substr(7, name.size() - 11);
        IntCond cond = IntCond::Eq;
        if (condition == "LG") {
            cond = IntCond::Ne;
        } else if (condition == "GT") {
            cond = IntCond::Gt;
        } else if (condition == "GE") {
            cond = IntCond::Ge;
        } else if (condition == "LT") {
            cond = IntCond::Lt;
        } else if (condition == "LE") {
            cond = IntCond::Le;
        }
        const u32 lhs = ReadDstOld(inst);
        const u32 rhs = Const32(u32(s32(inst.control.sopk.simm)));
        SetScc(Emit(Op::ICmp, Type::U1, true, {lhs, rhs}, u32(cond),
                    is_signed ? FlagSigned : 0));
        return;
    }
    if (name == "S_ADDK_I32" || name == "S_MULK_I32") {
        const u32 old = ReadDstOld(inst);
        const u32 constant = Const32(u32(s32(inst.control.sopk.simm)));
        if (name == "S_ADDK_I32") {
            const u32 result = Emit(Op::IAdd, Type::B32, true, {old, constant});
            write(result);
            SetScc(overflow(old, constant, result, false));
        } else {
            write(Emit(Op::IMul, Type::B32, true, {old, constant}));
        }
        return;
    }

    // SOP1 --------------------------------------------------------------------------------
    if (name == "S_MOV_B32" || name == "S_MOV_B64") {
        const bool wide = name.ends_with("_B64");
        write(src(0, wide ? Type::B64 : Type::B32));
        return;
    }
    if (name == "S_NOT_B32" || name == "S_NOT_B64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        const u32 result = Emit(Op::Not, type, true, {src(0, type)});
        write(result);
        set_scc_nonzero(result, type);
        return;
    }
    if (name == "S_WQM_B64") {
        write(Emit(Op::QuadMask, Type::B64, true, {src(0, Type::B64)}));
        return;
    }
    if (name == "S_BREV_B32") {
        write(Emit(Op::BitReverse, Type::B32, true, {src(0, Type::B32)}));
        return;
    }
    if (name == "S_BCNT1_I32_B32" || name == "S_BCNT1_I32_B64") {
        const bool wide = name.ends_with("_B64");
        const u32 result = Emit(Op::BitCount, Type::B32, true,
                                {src(0, wide ? Type::B64 : Type::B32)});
        write(result);
        set_scc_nonzero(result, Type::B32);
        return;
    }
    if (name == "S_FF1_I32_B32" || name == "S_FF1_I32_B64") {
        const bool wide = name.ends_with("_B64");
        write(Emit(Op::FindLsb, Type::B32, true, {src(0, wide ? Type::B64 : Type::B32)}));
        return;
    }
    if (name == "S_FLBIT_I32_B32" || name == "S_FLBIT_I32_B64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        const u32 value = src(0, type);
        const u32 msb = Emit(Op::FindMsb, Type::B32, true, {value});
        const u32 from_left = Emit(Op::ISub, Type::B32, true,
                                   {Const32(wide ? 63 : 31), msb});
        const u32 nonzero_flag = Emit(Op::ICmp, Type::U1, true, {value, wide ? Const64(0) : Const32(0)},
                                      u32(IntCond::Ne));
        write(Emit(Op::Select, Type::B32, true,
                   {nonzero_flag, from_left, Const32(0xffffffffu)}));
        return;
    }
    if (name == "S_BITSET0_B32" || name == "S_BITSET1_B32" ||
        name == "S_BITSET0_B64" || name == "S_BITSET1_B64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        const u32 old = ReadOperand(inst.dst[0], type);
        const u32 offset = Emit(Op::And, Type::B32, true,
                                {src(0, Type::B32), Const32(wide ? 0x3f : 0x1f)});
        const u32 bit_value = wide ? Const64(name.find("BITSET1") != std::string_view::npos ? 1 : 0)
                                   : Const32(name.find("BITSET1") != std::string_view::npos ? 1 : 0);
        write(Emit(Op::Bfi, type, true, {old, bit_value, offset, Const32(1)}));
        return;
    }
    if (name == "S_ABS_I32") {
        const u32 result = Emit(Op::IAbs, Type::B32, true, {src(0, Type::B32)});
        write(result);
        set_scc_nonzero(result, Type::B32);
        return;
    }
    if (name.find("SAVEEXEC") != std::string_view::npos) {
        const u32 old_exec = Exec();
        const u32 source = src(0, Type::B64);
        write(old_exec);
        // S_ANDN2_SAVEEXEC_B64 is EXEC = S0 & ~EXEC and S_ORN2_SAVEEXEC_B64 is
        // EXEC = S0 | ~EXEC: the negated operand is the old EXEC, not S0 (the old frontend's
        // S_SAVEEXEC_B64 negates `exec` for NegateMode::Src1).
        u32 mask = old_exec;
        if (name.find("ANDN2") != std::string_view::npos ||
            name.find("ORN2") != std::string_view::npos) {
            mask = Emit(Op::Not, Type::B64, true, {mask});
        }
        const bool is_or = name.find("_OR") != std::string_view::npos ||
                           name.find("ORN2") != std::string_view::npos ||
                           name.find("_NOR") != std::string_view::npos ||
                           name.find("XNOR") != std::string_view::npos;
        const bool is_xor = name.find("XOR") != std::string_view::npos;
        u32 result = Emit(is_or ? Op::Or : (is_xor ? Op::Xor : Op::And), Type::B64, true,
                          {mask, source});
        if (name.find("NAND") != std::string_view::npos ||
            name.find("NOR") != std::string_view::npos ||
            name.find("XNOR") != std::string_view::npos) {
            result = Emit(Op::Not, Type::B64, true, {result});
        }
        SetExec(result);
        SetScc(nonzero(result, Type::B64));
        return;
    }

    // SOPC --------------------------------------------------------------------------------
    if (name.starts_with("S_CMP_")) {
        const bool is_signed = name.find("_I32") != std::string_view::npos;
        const std::string_view condition = name.substr(6, name.size() - 10);
        IntCond cond = IntCond::Eq;
        if (condition == "LG") {
            cond = IntCond::Ne;
        } else if (condition == "GT") {
            cond = IntCond::Gt;
        } else if (condition == "GE") {
            cond = IntCond::Ge;
        } else if (condition == "LT") {
            cond = IntCond::Lt;
        } else if (condition == "LE") {
            cond = IntCond::Le;
        }
        SetScc(Emit(Op::ICmp, Type::U1, true, {src(0, Type::B32), src(1, Type::B32)},
                    u32(cond), is_signed ? FlagSigned : 0));
        return;
    }
    if (name == "S_BITCMP0_B32" || name == "S_BITCMP1_B32" || name == "S_BITCMP0_B64" ||
        name == "S_BITCMP1_B64") {
        const bool wide = name.ends_with("_B64");
        const Type type = wide ? Type::B64 : Type::B32;
        const u32 value = src(0, type);
        const u32 bitpos = Emit(Op::And, Type::B32, true,
                                {src(1, Type::B32), Const32(wide ? 0x3f : 0x1f)});
        // The bit position is one 32-bit SGPR even for _B64; the SPIR-V emitter widens it.
        const u32 shifted = Emit(Op::ShrL, type, true, {value, bitpos});
        const u32 bit = Emit(Op::And, type, true,
                             {shifted, wide ? Const64(1) : Const32(1)});
        const bool want_one = name.find("BITCMP1") != std::string_view::npos;
        SetScc(Emit(Op::ICmp, Type::U1, true,
                    {bit, wide ? Const64(want_one ? 1 : 0) : Const32(want_one ? 1 : 0)},
                    u32(IntCond::Eq)));
        return;
    }

    EmitFallback(inst, "scalar-alu");
}

} // namespace GcnV2::Ir
