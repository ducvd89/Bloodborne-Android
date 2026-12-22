// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/integer_interpolation.h"

#include <utility>
#include <vector>

namespace GcnV2::Ir {

namespace {

/// The truncations of the old backend's interpolated_integer_pass: ConvertU32F32, ConvertS32F32,
/// FPTrunc32 and FPFloor32.
bool IsTruncation(Op op) {
    switch (op) {
    case Op::CvtFToU:
    case Op::CvtFToI:
    case Op::FTrunc:
    case Op::FFloor:
        return true;
    default:
        return false;
    }
}

/// The interpolated value `value` is (possibly through a Bitcast of the B32 VGPR bits and the
/// Copy a register write adds). V_INTERP_P1_F32 (mode 0) leaves the destination as it was when the
/// host interpolates, so only P2 and MOV carry an interpolated value.
u32 InterpolatedSource(const Program& program, u32 value) {
    for (u32 depth = 0; depth < 8; ++depth) {
        if (value == NoValue || value >= program.values.size()) {
            return NoValue;
        }
        const ValueInfo& info = program.Value(value);
        if (info.kind != ValueKind::Inst || info.block >= program.blocks.size()) {
            return NoValue;
        }
        const Block& block = program.blocks[info.block];
        if (info.index >= block.insts.size()) {
            return NoValue;
        }
        const Inst& inst = block.insts[info.index];
        if (inst.op == Op::Interp) {
            const bool interpolated = inst.imm < program.mem.size() &&
                                      program.mem[inst.imm].kind == MemKind::Interp &&
                                      program.mem[inst.imm].interp_mode != 0;
            return interpolated ? value : NoValue;
        }
        const auto args = program.Args(inst);
        if ((inst.op != Op::Bitcast && inst.op != Op::Copy) || args.empty()) {
            return NoValue;
        }
        value = args[0];
    }
    return NoValue;
}

/// 1.0f + 2^-16: one nudge up in the float mantissa, away from zero on both signs, so a value
/// that fell just below an exact integer is pulled back onto it.
constexpr u32 NudgeBits = 0x3F800080u;

} // namespace

u32 ApplyIntegerInterpolationFix(Program& program) {
    u32 patched = 0;
    for (Block& block : program.blocks) {
        // The value table names each definition by its position in the block, and the insertion
        // shifts every later instruction: collect the truncations first (the chain lookups need
        // the unmodified positions even within this block) and rewrite the block once.
        struct Insertion {
            u32 at = 0;
            Inst nudge;
            Inst scaled;
            u32 result = NoValue;
        };
        std::vector<Insertion> insertions;
        for (u32 index = 0; index < block.insts.size(); ++index) {
            const Inst& inst = block.insts[index];
            const auto args = program.Args(inst);
            // Only a 32-bit interpolant exists (VINTRP writes one dword), and the FMul and the
            // conversion that follows are emitted with the operand's own type: a wider
            // conversion (V_CVT_I32_F64) is not this pattern and must not receive an F32 scale.
            // InterpolatedSource also rejects NoValue and out-of-range ids, so the type lookup
            // after it is in bounds.
            if (!IsTruncation(inst.op) || args.empty() ||
                InterpolatedSource(program, args[0]) == NoValue ||
                program.Value(args[0]).type != Type::F32) {
                continue;
            }
            const u32 arg0 = args[0];
            Insertion insertion;
            insertion.at = index;
            insertion.nudge.op = Op::Const;
            insertion.nudge.type = Type::F32;
            insertion.nudge.uniform = true;
            insertion.nudge.imm = NudgeBits;
            insertion.nudge.pc = inst.pc;
            insertion.nudge.result = program.AddValue(Type::F32, true, ValueKind::Inst);
            program.SetArgs(insertion.nudge, {});
            insertion.scaled.op = Op::FMul;
            insertion.scaled.type = Type::F32;
            insertion.scaled.uniform = program.Value(arg0).uniform;
            program.SetArgs(insertion.scaled, {arg0, insertion.nudge.result});
            insertion.scaled.pc = inst.pc;
            insertion.scaled.result =
                program.AddValue(Type::F32, insertion.scaled.uniform, ValueKind::Inst);
            insertion.result = insertion.scaled.result;
            insertions.push_back(std::move(insertion));
        }
        if (insertions.empty()) {
            continue;
        }
        std::vector<Inst> rewritten;
        rewritten.reserve(block.insts.size() + 2 * insertions.size());
        size_t next = 0;
        for (u32 index = 0; index < block.insts.size(); ++index) {
            const bool patch = next < insertions.size() && insertions[next].at == index;
            Inst inst = std::move(block.insts[index]);
            if (patch) {
                rewritten.push_back(std::move(insertions[next].nudge));
                rewritten.push_back(std::move(insertions[next].scaled));
                program.MutableArgs(inst)[0] = insertions[next].result;
                ++next;
                ++patched;
            }
            rewritten.push_back(std::move(inst));
        }
        block.insts = std::move(rewritten);
        for (u32 index = 0; index < block.insts.size(); ++index) {
            const u32 result = block.insts[index].result;
            if (result != NoValue) {
                program.Value(result).block = block.order;
                program.Value(result).index = index;
            }
        }
    }
    return patched;
}

} // namespace GcnV2::Ir
