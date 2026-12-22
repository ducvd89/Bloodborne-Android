// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: which machine registers an ALU instruction writes. The SSA
// builder collects definitions before translation; the translator uses the same rules (kept in
// one place so phi insertion and renaming cannot disagree).
#pragma once

#include <span>
#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/decode/isa.h"
#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

/// Appends the variable ids written by `inst` (an ALU, memory or interpolation instruction).
void CollectWrites(const GcnV2::Inst& inst, std::vector<u32>& out);

/// How many destination words `EmitOpaque` defines for a memory instruction (before the
/// explicit scalar/vector destination selection). Shared with defs.cpp so phi insertion and
/// renaming agree on multi-word SMRD/MIMG/DS loads.
[[nodiscard]] u32 MemoryWordCount(const GcnV2::Inst& inst) noexcept;

/// Whether `inst` updates SCC (so a phi is needed even though SCC is not an explicit operand).
[[nodiscard]] bool WritesScc(const GcnV2::Inst& inst);

/// Per-variable definition blocks over the reachable CFG.
void CollectDefinitionBlocks(std::span<const GcnV2::Inst> insts, const Cfg::Program& cfg,
                             std::vector<std::vector<u32>>& def_blocks,
                             std::span<const u8> skip_inst = {},
                             std::span<const u8> demote_inst = {});

/// The destination of a vector compare: SDWA may name an SGPR, plain VOPC uses dst[1] (VCC),
/// VOP3 uses dst[1] (an SGPR pair or VCC).
[[nodiscard]] const GcnV2::InstOperand* CompareDestination(const GcnV2::Inst& inst) noexcept;

/// Whether a memory opcode actually returns registers (stores and exports do not).
[[nodiscard]] bool MemoryHasDestination(const GcnV2::Inst& inst) noexcept;

} // namespace GcnV2::Ir
