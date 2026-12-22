// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 4: appending typed memory nodes and defining their result words.
#include <utility>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

u32 Emitter::AddMemory(const GcnV2::Inst& inst, MemInfo info, std::vector<u32> args, Type type,
                       bool uniform) {
    info.name = u16(program.mem_names.size());
    program.mem_names.emplace_back(inst.name);
    program.mem.push_back(info);
    const u32 payload = u32(program.mem.size() - 1);
    // A node without sibling result words is a group of one; DefineMemoryWords overwrites this
    // with the first word's payload index for the nodes of a multi-word instruction.
    program.mem[payload].group = payload;
    return program.AddInst(*block, MemOpcode(info.kind), type, uniform, std::move(args), payload,
                           0, current_pc);
}

void Emitter::AddMemoryVoid(const GcnV2::Inst& inst, MemInfo info, std::vector<u32> args) {
    info.name = u16(program.mem_names.size());
    program.mem_names.emplace_back(inst.name);
    program.mem.push_back(info);
    const u32 payload = u32(program.mem.size() - 1);
    program.mem[payload].group = payload;
    program.AddVoid(*block, MemOpcode(info.kind), std::move(args), payload, 0, current_pc);
}

void Emitter::DefineMemoryWords(const GcnV2::Inst& inst, const GcnV2::InstOperand& dst,
                                MemInfo info, const std::vector<u32>& args, u32 words) {
    if (words == 0) {
        // A legal zero-result access (e.g. MIMG with dmask 0) still has to appear as a typed
        // node, otherwise ir-check's decoded/typed accounting reports it as unrouted.
        AddMemoryVoid(inst, info, args);
        return;
    }
    const bool uniform_kind = info.kind == MemKind::ScalarLoad || info.kind == MemKind::Clock;
    if (dst.field != GcnV2::OperandField::ScalarGPR &&
        dst.field != GcnV2::OperandField::VectorGPR) {
        MemInfo scalar = info;
        scalar.word = 0;
        scalar.words = u8(words);
        const u32 value = AddMemory(inst, scalar, args, Type::B32, uniform_kind);
        WriteDstOperand(dst, value);
        return;
    }
    const bool scalar = dst.field == GcnV2::OperandField::ScalarGPR;
    const u32 first = u32(program.mem.size());
    for (u32 i = 0; i < words; ++i) {
        MemInfo word = info;
        word.word = u8(i);
        word.words = u8(words);
        // `offset` stays the instruction's base offset; the planner adds 4*word for the
        // consecutive results of scalar/buffer loads.
        const u32 value = AddMemory(inst, word, args, Type::B32, scalar ? true : uniform_kind);
        const VarKind kind = scalar ? VarKind::Sgpr : VarKind::Vgpr;
        DefineVar(VariableId(kind, dst.code + i), value);
    }
    // All result words name the first node so the planner and the SPIR-V emitter can find the
    // siblings of a multi-word load. Without this, a DWORDX16 produces fifteen nodes whose SSA
    // results are never emitted (they are skipped as non-first words).
    for (u32 i = 0; i < words; ++i) {
        program.mem[first + i].group = first;
    }
}

} // namespace GcnV2::Ir
