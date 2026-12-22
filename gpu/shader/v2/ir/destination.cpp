// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: typed values -> machine registers. A 64-bit value becomes two
// adjacent 32-bit variables (SGPR/VGPR pairs); VCC/EXEC half writes rebuild the whole mask; the
// result modifiers (omod/clamp) are applied before this step by the vector translator.
#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

namespace {

using GcnV2::OperandField;

bool Is64(const Program& program, u32 value) {
    return BitWidth(program.Value(value).type) == 64;
}

} // namespace

void Emitter::WriteDst(const GcnV2::Inst& inst, u32 value) {
    for (const GcnV2::InstOperand& dst : inst.dst) {
        if (dst.field != OperandField::Undefined && dst.type != GcnV2::ScalarType::Undefined) {
            WriteDstOperand(dst, value);
            return;
        }
    }
}

void Emitter::WriteDstOperand(const GcnV2::InstOperand& operand, u32 value) {
    // A value that already belongs to a register (a source of MOV, a helper reused by another
    // destination) must not be renamed in place: SSA values have exactly one owner. Give the
    // destination its own Copy node, which the interpreter folds and the emitter will ignore.
    if (value != NoValue && program.Value(value).var != NoVar) {
        value = Emit(Op::Copy, program.Value(value).type, program.Value(value).uniform, {value});
    }
    const bool wide = Is64(program, value);
    const auto store32 = [&](u32 v) -> u32 {
        const Type type = program.Value(v).type;
        // A VGPR holds bits; a float written to it keeps its float type in the variable stack
        // and only a consumer that wants the raw word pays the bitcast. Normalizing every write
        // to B32 made every float instruction pay a bitcast at its definition and again at each
        // use (the v2 module had 13x the old translator's OpBitcast count).
        if (type == Type::B32 || type == Type::F32) {
            return v;
        }
        if (BitWidth(type) < 32) {
            return ExtendValue(v, Type::B32, false);
        }
        if (BitWidth(type) == 64) {
            return Emit(Op::Lo32, Type::B32, program.Value(v).uniform, {v});
        }
        return BitcastValue(v, Type::B32);
    };
    const auto store64 = [&](u32 v) -> u32 {
        if (program.Value(v).type == Type::B64) {
            return v;
        }
        if (program.Value(v).type == Type::F64) {
            return BitcastValue(v, Type::B64);
        }
        return ExtendValue(v, Type::B64, false);
    };
    const auto write_mask = [&](VarKind kind, u32 v) {
        const u32 var = VariableId(kind, 0);
        if (wide) {
            DefineVar(var, store64(v));
            return;
        }
        const u32 bits = store32(v);
        const u32 old = ValueOfVar(var);
        const u32 result = operand.field == OperandField::VccHi ||
                                   operand.field == OperandField::ExecHi
                               ? Emit(Op::Make64, Type::B64, true,
                                      {Emit(Op::Lo32, Type::B32, true, {old}), bits})
                               : Emit(Op::Make64, Type::B64, true,
                                      {bits, Emit(Op::Hi32, Type::B32, true, {old})});
        DefineVar(var, result);
    };

    switch (operand.field) {
    case OperandField::ScalarGPR: {
        const u32 var = VariableId(VarKind::Sgpr, operand.code);
        if (wide) {
            const u32 raw = store64(value);
            const u32 lo = Emit(Op::Lo32, Type::B32, true, {raw});
            const u32 hi = Emit(Op::Hi32, Type::B32, true, {raw});
            DefineVar(var, lo);
            if (operand.code + 1 < SgprCount) {
                DefineVar(VariableId(VarKind::Sgpr, operand.code + 1), hi);
            }
        } else {
            DefineVar(var, store32(value));
        }
        break;
    }
    case OperandField::VectorGPR: {
        const u32 var = VariableId(VarKind::Vgpr, operand.code);
        // EXEC masks the writeback of a vector instruction: a lane outside the current mask
        // keeps the register's previous value. The structured branch around a saveexec is
        // uniform (EXEC is wave-wide), so without the select every invocation would take the
        // value the active lanes computed. The CFG analysis is a may-analysis: it can mark a
        // block whose EXEC is full (the select then passes the new value through), while a
        // block it leaves uniform has no EXEC narrowing on any path.
        const bool masked = block != nullptr && block->divergent;
        const u32 exec = masked ? Exec() : NoValue;
        const auto define_word = [&](u32 word_var, u32 word) {
            if (masked && DeferLaneSelect(word_var, ValueOfVar(word_var))) {
                DefineVar(word_var, word); // the block's end restores the inactive lanes
                return;
            }
            if (masked) {
                // The register may hold a float from an earlier float write; the select result
                // keeps the new value's type, the old value is reinterpreted to it.
                const u32 old = EnsureType(ValueOfVar(word_var), program.Value(word).type);
                word = Emit(Op::LaneSelect, program.Value(word).type, false,
                            {exec, word, old});
            }
            DefineVar(word_var, word);
        };
        if (wide) {
            const u32 raw = store64(value);
            const u32 lo = Emit(Op::Lo32, Type::B32, false, {raw});
            const u32 hi = Emit(Op::Hi32, Type::B32, false, {raw});
            define_word(var, lo);
            if (operand.code + 1 < VgprCount) {
                define_word(VariableId(VarKind::Vgpr, operand.code + 1), hi);
            }
        } else {
            define_word(var, store32(value));
        }
        break;
    }
    case OperandField::VccLo:
    case OperandField::VccHi:
        write_mask(VarKind::Vcc, value);
        break;
    case OperandField::ExecLo:
    case OperandField::ExecHi:
        write_mask(VarKind::Exec, value);
        break;
    case OperandField::Scc: {
        const u32 var = VariableId(VarKind::Scc, 0);
        if (program.Value(value).type == Type::U1) {
            DefineVar(var, value);
        } else {
            const u32 bits = EnsureType(value, Type::B32);
            DefineVar(var, Emit(Op::ICmp, Type::U1, true, {bits, Const32(0)},
                                u32(IntCond::Ne)));
        }
        break;
    }
    case OperandField::M0:
        DefineVar(VariableId(VarKind::M0, 0), store32(value));
        break;
    default:
        break;
    }
}

} // namespace GcnV2::Ir
