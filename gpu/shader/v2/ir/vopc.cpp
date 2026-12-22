// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 3: VOPC/VOP3 compares. The compare is a varying u1 per lane; Ballot
// turns it into the uniform VCC/SGPR mask. V_CMPX additionally masks with EXEC and writes EXEC.
#include <string_view>

#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

namespace {

bool IsCmpx(std::string_view name) {
    return name.starts_with("V_CMPX") || name.starts_with("V_CMPSX");
}

FpCond ParseFloatCondition(std::string_view name) {
    if (name.find("NLG") != std::string_view::npos) {
        return FpCond::Nlg;
    }
    if (name.find("NGE") != std::string_view::npos) {
        return FpCond::Nge;
    }
    if (name.find("NLE") != std::string_view::npos) {
        return FpCond::Nle;
    }
    if (name.find("NGT") != std::string_view::npos) {
        return FpCond::Ngt;
    }
    if (name.find("NLT") != std::string_view::npos) {
        return FpCond::Nlt;
    }
    if (name.find("NEQ") != std::string_view::npos || name.find("_LG_") != std::string_view::npos) {
        return FpCond::Lg;
    }
    if (name.find("_EQ_") != std::string_view::npos) {
        return FpCond::Eq;
    }
    if (name.find("_O_") != std::string_view::npos) {
        return FpCond::O;
    }
    if (name.find("_LE_") != std::string_view::npos) {
        return FpCond::Le;
    }
    if (name.find("_LT_") != std::string_view::npos) {
        return FpCond::Lt;
    }
    if (name.find("_GE_") != std::string_view::npos) {
        return FpCond::Ge;
    }
    if (name.find("_GT_") != std::string_view::npos) {
        return FpCond::Gt;
    }
    if (name.find("TRU") != std::string_view::npos || name.find("_T_") != std::string_view::npos) {
        return FpCond::Tru;
    }
    if (name.find("_U_") != std::string_view::npos) {
        return FpCond::U;
    }
    return FpCond::F;
}

IntCond ParseIntegerCondition(std::string_view name) {
    if (name.find("_T_") != std::string_view::npos ||
        name.find("TRU") != std::string_view::npos) {
        return IntCond::Tru;
    }
    if (name.find("_NE_") != std::string_view::npos || name.find("_LG_") != std::string_view::npos) {
        return IntCond::Ne;
    }
    if (name.find("_EQ_") != std::string_view::npos) {
        return IntCond::Eq;
    }
    if (name.find("_LE_") != std::string_view::npos) {
        return IntCond::Le;
    }
    if (name.find("_LT_") != std::string_view::npos) {
        return IntCond::Lt;
    }
    if (name.find("_GE_") != std::string_view::npos) {
        return IntCond::Ge;
    }
    if (name.find("_GT_") != std::string_view::npos) {
        return IntCond::Gt;
    }
    if (name.find("TRU") != std::string_view::npos) {
        return IntCond::Tru;
    }
    return IntCond::F;
}

} // namespace

void Emitter::TranslateVopc(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    const bool cmpx = IsCmpx(name);
    u32 condition;
    if (name.find("_CLASS_F") != std::string_view::npos) {
        const bool f64 = name.find("_CLASS_F64") != std::string_view::npos;
        const u32 value = ReadSrc(inst, 0, f64 ? Type::F64 : Type::F32);
        const u32 mask = ReadSrc(inst, 1, Type::B32);
        const u32 classes = Emit(Op::FPClass, Type::B32, false, {value});
        // The instruction tests set intersection, not equality: a NaN mask has two bits.
        const u32 hit = Emit(Op::And, Type::B32, false, {classes, mask});
        condition = Emit(Op::ICmp, Type::U1, false, {hit, Const32(0)}, u32(IntCond::Ne));
    } else if (name.find("_F32") != std::string_view::npos ||
               name.find("_F64") != std::string_view::npos ||
               name.find("_F16") != std::string_view::npos) {
        const bool f64 = name.find("_F64") != std::string_view::npos;
        if (name.find("_F16") != std::string_view::npos) {
            EmitFallback(inst, "vopc-f16");
            return;
        }
        const u32 a = ReadSrc(inst, 0, f64 ? Type::F64 : Type::F32);
        const u32 b = ReadSrc(inst, 1, f64 ? Type::F64 : Type::F32);
        condition = Emit(Op::FCmp, Type::U1, false, {a, b},
                         u32(ParseFloatCondition(name)));
    } else if (name.find("_I32") != std::string_view::npos ||
               name.find("_U32") != std::string_view::npos ||
               name.find("_I64") != std::string_view::npos ||
               name.find("_U64") != std::string_view::npos) {
        const bool wide = name.find("_I64") != std::string_view::npos ||
                          name.find("_U64") != std::string_view::npos;
        const bool sign = name.find("_I32") != std::string_view::npos ||
                          name.find("_I64") != std::string_view::npos;
        const u32 a = ReadSrc(inst, 0, wide ? Type::B64 : Type::B32);
        const u32 b = ReadSrc(inst, 1, wide ? Type::B64 : Type::B32);
        condition = Emit(Op::ICmp, Type::U1, false, {a, b}, u32(ParseIntegerCondition(name)),
                         sign ? FlagSigned : 0);
    } else {
        EmitFallback(inst, "vopc");
        return;
    }

    u32 mask;
    if (cmpx) {
        const u32 exec = Exec();
        const u32 active = Emit(Op::LaneMask, Type::U1, false, {exec});
        const u32 masked = Emit(Op::And, Type::U1, false, {condition, active});
        mask = Emit(Op::Ballot, Type::B64, true, {masked});
        SetExec(Emit(Op::And, Type::B64, true, {exec, mask}));
    } else {
        mask = Emit(Op::Ballot, Type::B64, true, {condition});
    }
    const GcnV2::InstOperand* dest = CompareDestination(inst);
    if (dest == nullptr) {
        EmitFallback(inst, "vopc-destination");
        return;
    }
    WriteDstOperand(*dest, mask);
}

} // namespace GcnV2::Ir
