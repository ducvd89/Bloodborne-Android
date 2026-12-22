// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 3: the internal SSA renamer/ALU translator. One instance walks the
// dominator tree of one program, keeps a per-variable value stack, and turns each GCN ALU
// instruction into typed IR nodes. Translation units are split by instruction group.
#pragma once

#include <array>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/decode/isa.h"
#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

class Emitter {
public:
    Emitter(std::span<const GcnV2::Inst> insts, const Cfg::Program& cfg,
            const Cfg::Dominators& dominators, Program& program)
        : insts{insts}, cfg{cfg}, dominators{dominators}, program{program} {
        entry_values.fill(NoValue);
    }

    /// Renames every reachable block in dominator-tree order and translates its instructions.
    void Run();

    // --- operands and destinations -------------------------------------------------------
    [[nodiscard]] u32 ReadOperand(const GcnV2::InstOperand& operand, Type want);
    [[nodiscard]] u32 ReadSrc(const GcnV2::Inst& inst, u32 index, Type want);
    [[nodiscard]] u32 ReadRaw(const GcnV2::InstOperand& operand, u32 bits);
    void WriteDst(const GcnV2::Inst& inst, u32 value);
    void WriteDstOperand(const GcnV2::InstOperand& operand, u32 value);
    void DefineVar(u32 var, u32 value);
    [[nodiscard]] u32 ValueOfVar(u32 var);

    /// Makes `value` a typed node of `want` (Bitcast for equal widths, extension for u1->b32).
    [[nodiscard]] u32 EnsureType(u32 value, Type want);
    [[nodiscard]] u32 BitcastValue(u32 value, Type want);
    [[nodiscard]] u32 ExtendValue(u32 value, Type want, bool sign);

    // --- node creation ------------------------------------------------------------------
    u32 Emit(Op op, Type type, bool uniform, std::vector<u32> args, u32 imm = 0, u32 flags = 0,
             u32 pc = 0);
    u32 Const32(u32 bits, bool uniform = true);
    u32 Const64(u64 bits, bool uniform = true);
    u32 ConstF32(f32 value, bool uniform = true);
    u32 ConstF64(f64 value, bool uniform = true);
    u32 ConstF16(u16 bits, bool uniform = true);
    u32 ConstU1(bool value, bool uniform = true);
    u32 ConvertConst(Type type, u64 bits, bool uniform = true);

    // --- instruction groups -------------------------------------------------------------
    void TranslateInstruction(const GcnV2::Inst& inst);
    void TranslateScalar(const GcnV2::Inst& inst);
    void TranslateVector(const GcnV2::Inst& inst);
    void TranslateVopc(const GcnV2::Inst& inst);

    // --- typed memory, export and interpolation (gpu/shader/v2/mem/) -------------------
    void EmitMemory(const GcnV2::Inst& inst);
    void EmitScalarMemory(const GcnV2::Inst& inst);
    void EmitBufferMemory(const GcnV2::Inst& inst);
    void EmitImageMemory(const GcnV2::Inst& inst);
    void EmitSharedMemory(const GcnV2::Inst& inst);
    void EmitExportInst(const GcnV2::Inst& inst);
    void EmitInterpInst(const GcnV2::Inst& inst);
    /// Appends a typed node with its payload and returns the result value.
    u32 AddMemory(const GcnV2::Inst& inst, MemInfo info, std::vector<u32> args, Type type,
                  bool uniform);
    /// Appends a typed node without a result (stores, exports, cache operations).
    void AddMemoryVoid(const GcnV2::Inst& inst, MemInfo info, std::vector<u32> args);
    /// Defines `words` consecutive destination registers, one node per word.
    void DefineMemoryWords(const GcnV2::Inst& inst, const GcnV2::InstOperand& dst, MemInfo info,
                           const std::vector<u32>& args, u32 words);

    /// Unknown or deliberately unsupported ALU instruction: one opaque node per destination.
    void EmitFallback(const GcnV2::Inst& inst, const char* reason);
    void NoteUnsupported(const GcnV2::Inst& inst, const char* reason);
    [[nodiscard]] u32 ApplyOutputModifiers(const GcnV2::Inst& inst, u32 value);

    // Helpers shared by the scalar/vector files.
    [[nodiscard]] u32 Scc();
    void SetScc(u32 value);
    [[nodiscard]] u32 Exec();
    void SetExec(u32 value);
    [[nodiscard]] u32 ReadDstOld(const GcnV2::Inst& inst) {
        return ReadOperand(inst.dst[0], Type::B32);
    }
    [[nodiscard]] u32 BoolToB32(u32 value) {
        return EnsureType(value, Type::B32);
    }

    [[nodiscard]] const Program& Ir() const {
        return program;
    }

private:
    friend class Renamer;
    void RenameBlock(u32 cfg_block);
    void FinishPhis();
    [[nodiscard]] u64 EntryBits(u32 var) const;

    std::span<const GcnV2::Inst> insts;
    const Cfg::Program& cfg;
    const Cfg::Dominators& dominators;
    Program& program;
    std::array<std::vector<u32>, VarCount> stacks;
    std::array<u32, VarCount> entry_values{};
    std::vector<std::vector<u32>> dom_children;
    std::vector<std::pair<u32, u32>> changes; ///< variable -> stack size before a push
    Block* block = nullptr;
    u32 block_index = 0;
    u32 current_pc = 0;
};

} // namespace GcnV2::Ir
