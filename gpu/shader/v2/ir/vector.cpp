// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: VOP1/VOP2/VOP3 arithmetic. A value computed from VGPR sources
// is varying even when every source is an SGPR; a value copied from a uniform SGPR stays
// uniform even in a VGPR. Wave-wide results (VCC/EXEC masks) are uniform. Floating results pass
// through VOP3 omod/clamp; integer carries go to dst[1] (VCC or an SGPR pair).
#include <string_view>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

void Emitter::TranslateVector(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    if (inst.encoding == GcnV2::Encoding::VOP3P) {
        EmitFallback(inst, "vop3p");
        return;
    }
    for (const auto& operand : inst.src) {
        if (operand.dpp.has_value()) {
            EmitFallback(inst, "dpp");
            return;
        }
    }
    if (name.starts_with("V_CMP")) {
        TranslateVopc(inst);
        return;
    }

    const auto src32 = [&](u32 i) { return ReadSrc(inst, i, Type::B32); };
    // The natural type of a 32-bit source: a VGPR that last held a float stays F32, so a
    // bit-preserving instruction (MOV, CNDMASK) can keep it and the next float consumer needs
    // no bitcast. SDWA and the abs/neg modifiers are bit operations, so those read B32.
    const auto natural32 = [&](u32 i) -> u32 {
        if (i >= inst.src_count || inst.src[i].field == GcnV2::OperandField::Undefined) {
            return src32(i);
        }
        const GcnV2::InstOperand& operand = inst.src[i];
        if (operand.sdwa_sel != GcnV2::SdwaSelector::Invalid ||
            operand.input_modifier.abs || operand.input_modifier.neg) {
            return src32(i);
        }
        return ReadRaw(operand, 32);
    };
    const auto srcf32 = [&](u32 i) { return ReadSrc(inst, i, Type::F32); };
    const auto src64 = [&](u32 i) { return ReadSrc(inst, i, Type::B64); };
    const auto srcf64 = [&](u32 i) { return ReadSrc(inst, i, Type::F64); };
    const auto write = [&](u32 value) {
        WriteDst(inst, ApplyOutputModifiers(inst, value));
    };
    const auto write_raw = [&](u32 value) { WriteDst(inst, value); };
    const auto write_carry = [&](u32 condition) {
        if (inst.dst[1].field != GcnV2::OperandField::Undefined) {
            // Like a compare, the carry-out mask holds zero for the lanes EXEC leaves out.
            const u32 active = Emit(Op::LaneMask, Type::U1, false, {Exec()});
            const u32 masked = Emit(Op::And, Type::U1, false, {condition, active});
            const u32 mask = Emit(Op::Ballot, Type::B64, true, {masked});
            WriteDstOperand(inst.dst[1], mask);
        }
    };
    const auto carry_in = [&]() -> u32 {
        u32 mask;
        if (inst.src[2].field != GcnV2::OperandField::Undefined) {
            mask = src64(2);
        } else {
            mask = ValueOfVar(VariableId(VarKind::Vcc, 0));
        }
        // The carry-in of V_ADDC/SUBB is the lane's bit of VCC (or the VOP3 SGPR pair),
        // not "any bit set in the wave mask".
        return Emit(Op::LaneMask, Type::U1, false, {mask});
    };
    const auto carry32 = [&](u32 condition) { return EnsureType(condition, Type::B32); };
    const auto shift5 = [&](u32 value) {
        return Emit(Op::And, Type::B32, true, {value, Const32(0x1f)});
    };
    const auto shift6 = [&](u32 value) {
        // The shift count is one 32-bit VGPR even for the _B64 forms; the emitter widens it.
        return Emit(Op::And, Type::B32, true, {value, Const32(0x3f)});
    };
    const auto bfe24 = [&](u32 value, bool sign) {
        return Emit(Op::Bfe, Type::B32, false, {value, Const32(0), Const32(24)}, 0,
                    sign ? FlagSigned : 0);
    };

    // VOP2 / VOP3 floating point ----------------------------------------------------------
    if (name == "V_ADD_F32") {
        write(Emit(Op::FAdd, Type::F32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_SUB_F32") {
        write(Emit(Op::FSub, Type::F32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_SUBREV_F32") {
        write(Emit(Op::FSub, Type::F32, false, {srcf32(1), srcf32(0)}));
        return;
    }
    if (name == "V_MUL_F32") {
        write(Emit(Op::FMul, Type::F32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_MUL_LEGACY_F32" || name == "V_MAC_LEGACY_F32") {
        const u32 a = srcf32(0);
        const u32 b = srcf32(1);
        const u32 zero = ConstF32(0.0f);
        const u32 either_zero = Emit(
            Op::Or, Type::U1, false,
            {Emit(Op::FCmp, Type::U1, false, {a, zero}, u32(FpCond::Eq)),
             Emit(Op::FCmp, Type::U1, false, {b, zero}, u32(FpCond::Eq))});
        u32 product = Emit(Op::FMul, Type::F32, false, {a, b});
        product = Emit(Op::Select, Type::F32, false, {either_zero, zero, product});
        if (name == "V_MAC_LEGACY_F32") {
            const u32 old = ReadOperand(inst.dst[0], Type::F32);
            product = Emit(Op::FAdd, Type::F32, false, {product, old});
        }
        write(product);
        return;
    }
    if (name == "V_MAC_F32") {
        const u32 old = ReadOperand(inst.dst[0], Type::F32);
        const u32 product = Emit(Op::FMul, Type::F32, false, {srcf32(0), srcf32(1)});
        write(Emit(Op::FAdd, Type::F32, false, {product, old}));
        return;
    }
    if (name == "V_MAD_F32" || name == "V_MAD_LEGACY_F32") {
        const u32 product = Emit(Op::FMul, Type::F32, false, {srcf32(0), srcf32(1)});
        write(Emit(Op::FAdd, Type::F32, false, {product, srcf32(2)}));
        return;
    }
    if (name == "V_FMA_F32") {
        write(Emit(Op::FFma, Type::F32, false, {srcf32(0), srcf32(1), srcf32(2)}));
        return;
    }
    if (name == "V_MADMK_F32") {
        const u32 product = Emit(Op::FMul, Type::F32, false, {srcf32(0), srcf32(2)});
        write(Emit(Op::FAdd, Type::F32, false, {product, srcf32(1)}));
        return;
    }
    if (name == "V_MADAK_F32") {
        // The old frontend maps V_MADAK_F32 to FPFma (vector_alu.cpp, the V_MADAK/V_FMA case):
        // the module must round once, as that path does.
        write(Emit(Op::FFma, Type::F32, false, {srcf32(0), srcf32(1), srcf32(2)}));
        return;
    }
    if (name == "V_MIN_F32" || name == "V_MAX_F32" || name == "V_MIN_LEGACY_F32" ||
        name == "V_MAX_LEGACY_F32") {
        const bool is_min = name.find("_MIN") != std::string_view::npos;
        const bool legacy = name.find("LEGACY") != std::string_view::npos;
        const u32 a = srcf32(0);
        const u32 b = srcf32(1);
        u32 result = Emit(is_min ? Op::FMin : Op::FMax, Type::F32, false, {a, b});
        if (legacy) {
            const u32 nan = Emit(Op::Or, Type::U1, false,
                                 {Emit(Op::FIsNan, Type::U1, false, {a}),
                                  Emit(Op::FIsNan, Type::U1, false, {b})});
            result = Emit(Op::Select, Type::F32, false, {nan, b, result});
        }
        write(result);
        return;
    }
    if (name == "V_MIN3_F32" || name == "V_MAX3_F32" || name == "V_MED3_F32") {
        const Op op = name.find("MIN3") != std::string_view::npos  ? Op::FMin3
                      : name.find("MAX3") != std::string_view::npos ? Op::FMax3
                                                                    : Op::FMed3;
        write(Emit(op, Type::F32, false, {srcf32(0), srcf32(1), srcf32(2)}));
        return;
    }
    if (name == "V_MIN3_I32" || name == "V_MAX3_I32" || name == "V_MED3_I32" ||
        name == "V_MIN3_U32" || name == "V_MAX3_U32" || name == "V_MED3_U32") {
        const bool sign = name.find("_I32") != std::string_view::npos;
        const u32 flags = sign ? FlagSigned : 0;
        const u32 a = src32(0);
        const u32 b = src32(1);
        const u32 c = src32(2);
        u32 result;
        if (name.find("MIN3") != std::string_view::npos) {
            result = Emit(Op::IMin, Type::B32, false,
                          {Emit(Op::IMin, Type::B32, false, {a, b}, 0, flags), c}, 0, flags);
        } else if (name.find("MAX3") != std::string_view::npos) {
            result = Emit(Op::IMax, Type::B32, false,
                          {Emit(Op::IMax, Type::B32, false, {a, b}, 0, flags), c}, 0, flags);
        } else {
            const u32 lo = Emit(Op::IMin, Type::B32, false, {a, b}, 0, flags);
            const u32 hi = Emit(Op::IMax, Type::B32, false, {a, b}, 0, flags);
            const u32 clamped = Emit(Op::IMin, Type::B32, false, {hi, c}, 0, flags);
            result = Emit(Op::IMax, Type::B32, false, {lo, clamped}, 0, flags);
        }
        write_raw(result);
        return;
    }
    if (name == "V_ADD_F64" || name == "V_SUB_F64" || name == "V_MUL_F64" ||
        name == "V_MIN_F64" || name == "V_MAX_F64" || name == "V_FMA_F64" ||
        name == "V_MAD_F64") {
        const Op op = name.find("ADD") != std::string_view::npos   ? Op::FAdd
                      : name.find("SUB") != std::string_view::npos ? Op::FSub
                      : name.find("MUL") != std::string_view::npos ? Op::FMul
                      : name.find("MIN") != std::string_view::npos ? Op::FMin
                      : name.find("MAX") != std::string_view::npos ? Op::FMax
                                                                   : Op::FFma;
        const u32 a = srcf64(0);
        const u32 b = srcf64(1);
        const u32 result = op == Op::FFma ? Emit(op, Type::F64, false, {a, b, srcf64(2)})
                                          : Emit(op, Type::F64, false, {a, b});
        write(result);
        return;
    }

    // Integer arithmetic ------------------------------------------------------------------
    if (name == "V_ADD_I32" || name == "V_SUB_I32" || name == "V_SUBREV_I32") {
        const u32 a = src32(0);
        const u32 b = src32(1);
        const bool sub = name != "V_ADD_I32";
        const bool reverse = name == "V_SUBREV_I32";
        const u32 result = Emit(sub ? Op::ISub : Op::IAdd, Type::B32, false,
                                {reverse ? b : a, reverse ? a : b});
        write_raw(result);
        const u32 carry = sub
                              ? Emit(Op::ICmp, Type::U1, false,
                                     {reverse ? a : b, reverse ? b : a}, u32(IntCond::Gt))
                              : Emit(Op::ICmp, Type::U1, false, {result, a}, u32(IntCond::Lt));
        write_carry(carry);
        return;
    }
    if (name == "V_ADDC_U32" || name == "V_SUBB_U32" || name == "V_SUBBREV_U32") {
        const u32 a = src32(0);
        const u32 b = src32(1);
        const u32 carry = carry_in();
        if (name == "V_ADDC_U32") {
            const u32 sum = Emit(Op::IAdd, Type::B32, false, {a, b});
            const u32 result = Emit(Op::IAdd, Type::B32, false, {sum, carry32(carry)});
            write_raw(result);
            const u32 c1 = Emit(Op::ICmp, Type::U1, false, {sum, a}, u32(IntCond::Lt));
            const u32 c2 = Emit(Op::ICmp, Type::U1, false, {result, sum}, u32(IntCond::Lt));
            write_carry(Emit(Op::Or, Type::U1, false, {c1, c2}));
        } else {
            const bool reverse = name == "V_SUBBREV_U32";
            const u32 lhs = reverse ? b : a;
            const u32 rhs = reverse ? a : b;
            const u32 difference = Emit(Op::ISub, Type::B32, false, {lhs, rhs});
            const u32 result = Emit(Op::ISub, Type::B32, false, {difference, carry32(carry)});
            write_raw(result);
            const u32 underflow = Emit(Op::ICmp, Type::U1, false, {rhs, lhs}, u32(IntCond::Gt));
            const u32 borrow2 = Emit(Op::ICmp, Type::U1, false, {carry32(carry), difference},
                                     u32(IntCond::Gt));
            write_carry(Emit(Op::Or, Type::U1, false, {underflow, borrow2}));
        }
        return;
    }
    if (name == "V_MUL_LO_U32" || name == "V_MUL_LO_I32") {
        write_raw(Emit(Op::IMul, Type::B32, false, {src32(0), src32(1)}));
        return;
    }
    if (name == "V_MUL_HI_U32" || name == "V_MUL_HI_I32") {
        write_raw(Emit(Op::IMulHi, Type::B32, false, {src32(0), src32(1)}, 0,
                       name.ends_with("I32") ? FlagSigned : 0));
        return;
    }
    if (name == "V_MUL_I32_I24" || name == "V_MUL_U32_U24") {
        const bool sign = name.find("I24") != std::string_view::npos;
        write_raw(Emit(Op::IMul, Type::B32, false,
                       {bfe24(src32(0), sign), bfe24(src32(1), sign)}));
        return;
    }
    if (name == "V_MAD_I32_I24" || name == "V_MAD_U32_U24") {
        const bool sign = name.find("I24") != std::string_view::npos;
        const u32 product = Emit(Op::IMul, Type::B32, false,
                                 {bfe24(src32(0), sign), bfe24(src32(1), sign)});
        write_raw(Emit(Op::IAdd, Type::B32, false, {product, src32(2)}));
        return;
    }
    if (name == "V_MAD_U64_U32" || name == "V_MAD_I64_I32") {
        const bool sign = name == "V_MAD_I64_I32";
        const u32 a = ExtendValue(src32(0), Type::B64, sign);
        const u32 b = ExtendValue(src32(1), Type::B64, sign);
        const u32 c = inst.src[2].field == GcnV2::OperandField::Undefined ? Const64(0)
                                                                         : src64(2);
        const u32 product = Emit(Op::IMul, Type::B64, false, {a, b});
        const u32 sum = Emit(Op::IAdd, Type::B64, false, {product, c});
        write_raw(sum);
        const u32 below_product = Emit(Op::ICmp, Type::U1, false, {sum, product},
                                       u32(IntCond::Lt));
        const u32 below_addend = Emit(Op::ICmp, Type::U1, false, {sum, c}, u32(IntCond::Lt));
        write_carry(Emit(Op::Or, Type::U1, false, {below_product, below_addend}));
        return;
    }
    if (name == "V_ADD3_U32") {
        const u32 sum = Emit(Op::IAdd, Type::B32, false, {src32(1), src32(2)});
        write_raw(Emit(Op::IAdd, Type::B32, false, {src32(0), sum}));
        return;
    }
    if (name == "V_ADD_LSHL_U32") {
        const u32 sum = Emit(Op::IAdd, Type::B32, false, {src32(0), src32(1)});
        write_raw(Emit(Op::Shl, Type::B32, false, {sum, shift5(src32(2))}));
        return;
    }
    if (name == "V_LSHL_ADD_U32") {
        const u32 shifted = Emit(Op::Shl, Type::B32, false, {src32(0), shift5(src32(1))});
        write_raw(Emit(Op::IAdd, Type::B32, false, {shifted, src32(2)}));
        return;
    }
    if (name == "V_LSHL_OR_B32") {
        const u32 shifted = Emit(Op::Shl, Type::B32, false, {src32(0), shift5(src32(1))});
        write_raw(Emit(Op::Or, Type::B32, false, {shifted, src32(2)}));
        return;
    }
    if (name == "V_AND_OR_B32") {
        const u32 both = Emit(Op::And, Type::B32, false, {src32(0), src32(1)});
        write_raw(Emit(Op::Or, Type::B32, false, {both, src32(2)}));
        return;
    }
    if (name == "V_OR3_B32") {
        const u32 both = Emit(Op::Or, Type::B32, false, {src32(0), src32(1)});
        write_raw(Emit(Op::Or, Type::B32, false, {both, src32(2)}));
        return;
    }
    if (name == "V_MIN_I32" || name == "V_MAX_I32" || name == "V_MIN_U32" ||
        name == "V_MAX_U32") {
        const bool is_min = name.find("_MIN") != std::string_view::npos;
        const bool sign = name.find("_I32") != std::string_view::npos;
        write_raw(Emit(is_min ? Op::IMin : Op::IMax, Type::B32, false, {src32(0), src32(1)},
                       0, sign ? FlagSigned : 0));
        return;
    }
    if (name == "V_BFE_U32" || name == "V_BFE_I32") {
        const u32 offset = Emit(Op::And, Type::B32, false, {src32(1), Const32(0x1f)});
        const u32 count = Emit(Op::And, Type::B32, false, {src32(2), Const32(0x1f)});
        write_raw(Emit(Op::Bfe, Type::B32, false, {src32(0), offset, count}, 0,
                       name.ends_with("I32") ? FlagSigned : 0));
        return;
    }
    if (name == "V_BFI_B32") {
        const u32 a = src32(0);
        const u32 b = src32(1);
        const u32 c = src32(2);
        const u32 both = Emit(Op::And, Type::B32, false, {a, b});
        const u32 other = Emit(Op::And, Type::B32, false,
                               {Emit(Op::Not, Type::B32, false, {a}), c});
        write_raw(Emit(Op::Or, Type::B32, false, {both, other}));
        return;
    }
    if (name == "V_BFM_B32") {
        write_raw(Emit(Op::Bfm, Type::B32, false, {src32(0), src32(1)}));
        return;
    }
    if (name == "V_ALIGNBIT_B32") {
        write_raw(Emit(Op::AlignBit, Type::B32, false, {src32(0), src32(1), src32(2)}));
        return;
    }
    if (name == "V_ALIGNBYTE_B32") {
        write_raw(Emit(Op::AlignByte, Type::B32, false, {src32(0), src32(1), src32(2)}));
        return;
    }
    if (name == "V_SAD_U32") {
        write_raw(Emit(Op::SadU32, Type::B32, false, {src32(0), src32(1), src32(2)}));
        return;
    }
    if (name == "V_LSHL_B64" || name == "V_LSHR_B64" || name == "V_ASHR_I64" ||
        name == "V_LSHLREV_B64" || name == "V_LSHRREV_B64" || name == "V_ASHRREV_I64") {
        const Op op = name.find("LSHL") != std::string_view::npos  ? Op::Shl
                      : name.find("ASHR") != std::string_view::npos ? Op::ShrA
                                                                    : Op::ShrL;
        const bool rev = name.find("REV") != std::string_view::npos;
        write_raw(Emit(op, Type::B64, false,
                       {rev ? src64(1) : src64(0), shift6(src32(rev ? 0 : 1))}));
        return;
    }

    // Bit logic and shifts -----------------------------------------------------------------
    if (name == "V_AND_B32" || name == "V_OR_B32" || name == "V_XOR_B32") {
        const Op op = name == "V_AND_B32" ? Op::And : (name == "V_OR_B32" ? Op::Or : Op::Xor);
        write_raw(Emit(op, Type::B32, false, {src32(0), src32(1)}));
        return;
    }
    if (name == "V_NOT_B32") {
        write_raw(Emit(Op::Not, Type::B32, false, {src32(0)}));
        return;
    }
    if (name == "V_LSHLREV_B32" || name == "V_LSHRREV_B32" || name == "V_ASHRREV_I32" ||
        name == "V_LSHL_B32" || name == "V_LSHR_B32" || name == "V_ASHR_I32") {
        const bool rev = name.find("REV") != std::string_view::npos;
        const Op op = name.find("LSHL") != std::string_view::npos  ? Op::Shl
                      : name.find("ASHR") != std::string_view::npos ? Op::ShrA
                                                                    : Op::ShrL;
        const u32 amount = shift5(src32(rev ? 0 : 1));
        const u32 value = src32(rev ? 1 : 0);
        write_raw(Emit(op, Type::B32, false, {value, amount}));
        return;
    }

    // Lane and wave operations -------------------------------------------------------------
    if (name == "V_READFIRSTLANE_B32") {
        const u32 value = ReadSrc(inst, 0, Type::B32);
        // The lane is the lowest one EXEC holds (lane 0 when none): the module needs EXEC, the
        // invocations it runs stay active however the wave masked them.
        write_raw(Emit(Op::ReadFirstLane, Type::B32, true, {value, Exec()}));
        return;
    }
    if (name == "V_READLANE_B32") {
        const u32 value = ReadSrc(inst, 0, Type::B32);
        const u32 lane = ReadSrc(inst, 1, Type::B32);
        write_raw(Emit(Op::ReadLane, Type::B32, true, {value, lane}));
        return;
    }
    if (name == "V_WRITELANE_B32") {
        const u32 old = ReadOperand(inst.dst[0], Type::B32);
        const u32 value = ReadSrc(inst, 0, Type::B32);
        const u32 lane = ReadSrc(inst, 1, Type::B32);
        // bbport (not upstream's): the instruction ignores EXEC. WriteDst would keep the old value
        // of an inactive lane in a divergent block and lose SGPRs spilled to its lanes
        // (Bloodborne cs 4ca76892); such a block never defers its selects (rename.cpp).
        const u32 written = Emit(Op::WriteLane, Type::B32, false, {old, value, lane});
        if (inst.dst[0].field == OperandField::VectorGPR) {
            DefineVar(VariableId(VarKind::Vgpr, inst.dst[0].code), written);
        } else {
            write_raw(written);
        }
        return;
    }
    if (name == "V_CNDMASK_B32") {
        u32 mask;
        if (inst.src[2].field != GcnV2::OperandField::Undefined) {
            mask = src64(2);
        } else {
            mask = ValueOfVar(VariableId(VarKind::Vcc, 0));
        }
        u32 on_true = natural32(1);
        u32 on_false = natural32(0);
        Type result_type = Type::B32;
        if (program.Value(on_true).type == program.Value(on_false).type &&
            BitWidth(program.Value(on_true).type) == 32) {
            result_type = program.Value(on_true).type;
        } else {
            on_true = EnsureType(on_true, Type::B32);
            on_false = EnsureType(on_false, Type::B32);
        }
        write_raw(Emit(Op::LaneSelect, result_type, false, {mask, on_true, on_false}));
        return;
    }
    if (name == "V_MBCNT_LO_U32_B32" || name == "V_MBCNT_HI_U32_B32") {
        const u32 add = src32(1);
        const u32 mask = src32(0);
        write_raw(Emit(Op::Mbcnt, Type::B32, false, {add, mask}, 0,
                       name.find("HI") != std::string_view::npos ? FlagHigh : 0));
        return;
    }
    if (name == "V_BCNT_U32_B32") {
        const u32 count = Emit(Op::BitCount, Type::B32, false, {src32(0)});
        write_raw(Emit(Op::IAdd, Type::B32, false, {count, src32(1)}));
        return;
    }

    // Conversions and packing --------------------------------------------------------------
    if (name == "V_MOV_B32") {
        write_raw(natural32(0));
        return;
    }
    if (name == "V_CVT_F32_I32" || name == "V_CVT_F32_U32" ||
        name == "V_CVT_F64_I32" || name == "V_CVT_F64_U32") {
        const bool sign = name.find("_I32") != std::string_view::npos;
        const bool wide = name.find("F64") != std::string_view::npos;
        write_raw(Emit(sign ? Op::CvtIToF : Op::CvtUToF, wide ? Type::F64 : Type::F32, false,
                       {src32(0)}));
        return;
    }
    if (name == "V_CVT_I32_F32" || name == "V_CVT_U32_F32" ||
        name == "V_CVT_I32_F64" || name == "V_CVT_U32_F64") {
        const bool sign = name.find("_I32") != std::string_view::npos;
        const bool wide = name.find("F64") != std::string_view::npos;
        write_raw(Emit(sign ? Op::CvtFToI : Op::CvtFToU, Type::B32, false,
                       {wide ? srcf64(0) : srcf32(0)}));
        return;
    }
    if (name == "V_CVT_F32_F64" || name == "V_CVT_F64_F32") {
        const bool to64 = name.ends_with("F64_F32");
        write_raw(Emit(Op::FConvert, to64 ? Type::F64 : Type::F32, false,
                       {to64 ? srcf32(0) : srcf64(0)}));
        return;
    }
    if (name == "V_CVT_F16_F32") {
        const u32 half = Emit(Op::F32ToF16, Type::F16, false, {srcf32(0)});
        write_raw(half);
        return;
    }
    if (name == "V_CVT_F32_F16") {
        const u32 half = Emit(Op::UnpackF16, Type::F16, false, {src32(0)});
        write_raw(Emit(Op::F16ToF32, Type::F32, false, {half}));
        return;
    }
    if (name == "V_CVT_PKRTZ_F16_F32") {
        // The old backend's OpPackHalf2x16 is the truncating pack here; two scalar
        // OpFConvert + pack would round to nearest and differ by one fp16 ulp.
        write_raw(Emit(Op::Pack2xF16, Type::B32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_CVT_PKNORM_U16_F32") {
        write_raw(Emit(Op::PackNormU16, Type::B32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_CVT_PKNORM_I16_F32") {
        write_raw(Emit(Op::PackNormI16, Type::B32, false, {srcf32(0), srcf32(1)}));
        return;
    }
    if (name == "V_CVT_PK_U16_U32") {
        write_raw(Emit(Op::PackU16, Type::B32, false, {src32(0), src32(1)}));
        return;
    }
    if (name == "V_CVT_PK_I16_I32") {
        write_raw(Emit(Op::PackI16, Type::B32, false, {src32(0), src32(1)}));
        return;
    }
    if (name == "V_CVT_PK_U8_F32") {
        write_raw(Emit(Op::PackU8, Type::B32, false,
                       {srcf32(0), src32(1), src32(2)}));
        return;
    }
    if (name == "V_CVT_F32_UBYTE0" || name == "V_CVT_F32_UBYTE1" ||
        name == "V_CVT_F32_UBYTE2" || name == "V_CVT_F32_UBYTE3") {
        const u32 byte = u32(name.back() - '0');
        const u32 bits = Emit(Op::Bfe, Type::B32, false,
                              {src32(0), Const32(byte * 8), Const32(8)});
        write_raw(Emit(Op::CvtUToF, Type::F32, false, {bits}));
        return;
    }
    if (name == "V_CVT_FLR_I32_F32" || name == "V_CVT_RPI_I32_F32") {
        u32 value = srcf32(0);
        if (name == "V_CVT_FLR_I32_F32") {
            value = Emit(Op::FFloor, Type::F32, false, {value});
        } else {
            value = Emit(Op::FAdd, Type::F32, false, {value, ConstF32(0.5f)});
            value = Emit(Op::FFloor, Type::F32, false, {value});
        }
        write_raw(Emit(Op::CvtFToI, Type::B32, false, {value}));
        return;
    }
    if (name == "V_CVT_OFF_F32_I4") {
        EmitFallback(inst, "cvt-off");
        return;
    }

    // Unary float --------------------------------------------------------------------------
    if (name == "V_FRACT_F32" || name == "V_TRUNC_F32" || name == "V_CEIL_F32" ||
        name == "V_RNDNE_F32" || name == "V_FLOOR_F32" || name == "V_EXP_F32" ||
        name == "V_LOG_F32" || name == "V_LOG_CLAMP_F32" || name == "V_RCP_F32" ||
        name == "V_RCP_IFLAG_F32" || name == "V_RCP_CLAMP_F32" || name == "V_RSQ_F32" ||
        name == "V_RSQ_CLAMP_F32" || name == "V_RSQ_LEGACY_F32" || name == "V_SQRT_F32" ||
        name == "V_SIN_F32" || name == "V_COS_F32" || name == "V_RCP_F64") {
        const bool wide = name.ends_with("F64");
        const Type type = wide ? Type::F64 : Type::F32;
        const Op op = name.find("FRACT") != std::string_view::npos  ? Op::FFract
                      : name.find("TRUNC") != std::string_view::npos ? Op::FTrunc
                      : name.find("CEIL") != std::string_view::npos  ? Op::FCeil
                      : name.find("RNDNE") != std::string_view::npos ? Op::FRndNe
                      : name.find("FLOOR") != std::string_view::npos ? Op::FFloor
                      : name.find("EXP") != std::string_view::npos   ? Op::FExp2
                      : name.find("LOG") != std::string_view::npos   ? Op::FLog2
                      : name.find("RSQ") != std::string_view::npos   ? Op::FRsqrt
                      : name.find("SQRT") != std::string_view::npos  ? Op::FSqrt
                      : name.find("SIN") != std::string_view::npos   ? Op::FSin
                      : name.find("COS") != std::string_view::npos   ? Op::FCos
                                                                    : Op::FRcp;
        write(Emit(op, type, false, {wide ? srcf64(0) : srcf32(0)}));
        return;
    }
    if (name == "V_RCP_LEGACY_F32") {
        const u32 source = srcf32(0);
        u32 result = Emit(Op::FRcp, Type::F32, false, {source});
        const u32 is_inf = Emit(Op::FIsInf, Type::U1, false, {result});
        const u32 sign = Emit(Op::ShrL, Type::B32, false,
                              {Emit(Op::Bitcast, Type::B32, false, {result}), Const32(31)});
        const u32 negative = Emit(Op::ICmp, Type::U1, false, {sign, Const32(0)},
                                  u32(IntCond::Ne));
        const u32 zero = Emit(Op::Select, Type::F32, false,
                              {negative, ConstF32(-0.0f), ConstF32(0.0f)});
        result = Emit(Op::Select, Type::F32, false, {is_inf, zero, result});
        write(result);
        return;
    }
    if (name == "V_FFBL_B32") {
        write_raw(Emit(Op::FindLsb, Type::B32, false, {src32(0)}));
        return;
    }
    if (name == "V_FFBH_U32" || name == "V_FFBH_I32") {
        const u32 value = src32(0);
        const bool sign_search = name == "V_FFBH_I32";
        const u32 msb = Emit(sign_search ? Op::FindSMsb : Op::FindMsb, Type::B32, false, {value});
        const u32 from_left = Emit(Op::ISub, Type::B32, false, {Const32(31), msb});
        const u32 valid = sign_search
                              ? Emit(Op::And, Type::U1, false,
                                     {Emit(Op::ICmp, Type::U1, false, {value, Const32(0)},
                                           u32(IntCond::Ne)),
                                      Emit(Op::ICmp, Type::U1, false, {value, Const32(0xffffffffu)},
                                           u32(IntCond::Ne))})
                              : Emit(Op::ICmp, Type::U1, false, {value, Const32(0)},
                                     u32(IntCond::Ne));
        write_raw(Emit(Op::Select, Type::B32, false,
                       {valid, from_left, Const32(0xffffffffu)}));
        return;
    }
    if (name == "V_LDEXP_F32") {
        write(Emit(Op::FLdexp, Type::F32, false, {srcf32(0), src32(1)}));
        return;
    }
    if (name == "V_BFREV_B32") {
        write_raw(Emit(Op::BitReverse, Type::B32, false, {src32(0)}));
        return;
    }
    if (name == "V_NOP") {
        program.AddVoid(*block, Op::Nop, {}, 0, 0, current_pc);
        return;
    }

    // Cube map helpers (the non-native sequence from the ISA).
    if (name == "V_CUBEID_F32" || name == "V_CUBESC_F32" || name == "V_CUBETC_F32" ||
        name == "V_CUBEMA_F32") {
        const u32 x = srcf32(0);
        const u32 y = srcf32(1);
        const u32 z = srcf32(2);
        const auto abs = [&](u32 v) { return Emit(Op::FAbs, Type::F32, false, {v}); };
        const auto ge = [&](u32 a, u32 b) {
            return Emit(Op::FCmp, Type::U1, false, {a, b}, u32(FpCond::Ge));
        };
        const auto lt_zero = [&](u32 v) {
            return Emit(Op::FCmp, Type::U1, false, {v, ConstF32(0.0f)}, u32(FpCond::Lt));
        };
        const u32 abs_x = abs(x);
        const u32 abs_y = abs(y);
        const u32 abs_z = abs(z);
        const u32 z_major = Emit(Op::And, Type::U1, false,
                                 {ge(abs_z, abs_x), ge(abs_z, abs_y)});
        const u32 y_major = ge(abs_y, abs_x);
        const auto choose = [&](u32 xr, u32 yr, u32 zr) {
            return Emit(Op::Select, Type::F32, false,
                        {z_major, zr, Emit(Op::Select, Type::F32, false, {y_major, yr, xr})});
        };
        u32 result;
        if (name == "V_CUBEID_F32") {
            const u32 xf = Emit(Op::Select, Type::F32, false,
                                {lt_zero(x), ConstF32(1.0f), ConstF32(0.0f)});
            const u32 yf = Emit(Op::Select, Type::F32, false,
                                {lt_zero(y), ConstF32(3.0f), ConstF32(2.0f)});
            const u32 zf = Emit(Op::Select, Type::F32, false,
                                {lt_zero(z), ConstF32(5.0f), ConstF32(4.0f)});
            result = choose(xf, yf, zf);
        } else if (name == "V_CUBESC_F32") {
            const u32 x_neg = lt_zero(x);
            const u32 z_neg = lt_zero(z);
            const u32 x_sc = Emit(Op::Select, Type::F32, false,
                                  {x_neg, z, Emit(Op::FNeg, Type::F32, false, {z})});
            const u32 z_sc = Emit(Op::Select, Type::F32, false,
                                  {z_neg, Emit(Op::FNeg, Type::F32, false, {x}), x});
            result = choose(x_sc, x, z_sc);
        } else if (name == "V_CUBETC_F32") {
            const u32 y_neg = lt_zero(y);
            const u32 x_tc = Emit(Op::FNeg, Type::F32, false, {y});
            const u32 y_tc = Emit(Op::Select, Type::F32, false,
                                  {y_neg, Emit(Op::FNeg, Type::F32, false, {z}), z});
            result = choose(x_tc, y_tc, x_tc);
        } else {
            const u32 two = ConstF32(2.0f);
            result = choose(Emit(Op::FMul, Type::F32, false, {x, two}),
                            Emit(Op::FMul, Type::F32, false, {y, two}),
                            Emit(Op::FMul, Type::F32, false, {z, two}));
        }
        write(result);
        return;
    }

    EmitFallback(inst, "vector-alu");
}

} // namespace GcnV2::Ir
