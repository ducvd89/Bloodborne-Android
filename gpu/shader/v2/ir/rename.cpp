// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 3: SSA renaming. Values live in per-variable stacks; walking the
// dominator tree pushes definitions and restores the stack at block exit, and every edge
// records the current value into the successor's phi.
#include "shader/v2/ir/emitter.h"

#include <algorithm>

namespace GcnV2::Ir {

u64 Emitter::EntryBits(u32 var) const {
    switch (VariableOf(var).kind) {
    case VarKind::Exec:
        return ~u64{0};
    case VarKind::Vcc:
    case VarKind::Scc:
    case VarKind::M0:
        return 0;
    default:
        return 0;
    }
}

u32 Emitter::ValueOfVar(u32 var) {
    auto& stack = stacks[var];
    if (!stack.empty()) {
        return stack.back();
    }
    if (entry_values[var] == NoValue) {
        entry_values[var] = program.AddValue(VariableType(var), VariableUniform(var),
                                             ValueKind::Entry, var, EntryBits(var));
    }
    stack.push_back(entry_values[var]);
    return entry_values[var];
}

void Emitter::DefineVar(u32 var, u32 value) {
    if (var == NoVar || var >= VarCount) {
        return;
    }
    program.Value(value).var = var;
    auto& stack = stacks[var];
    changes.emplace_back(var, u32(stack.size()));
    stack.push_back(value);
}

void Emitter::RenameBlock(u32 cfg_block) {
    if (cfg_block >= program.block_of_cfg.size()) {
        return;
    }
    const u32 ir_index = program.block_of_cfg[cfg_block];
    if (ir_index == NoBlock) {
        return;
    }
    const size_t change_mark = changes.size();
    block = &program.blocks[ir_index];
    block_index = ir_index;
    Block& ir_block = *block;

    for (Phi& phi : ir_block.phis) {
        DefineVar(phi.var, phi.result);
    }

    const Cfg::Block& machine_block = cfg.blocks[cfg_block];
    for (u32 i = machine_block.begin_index; i <= machine_block.end_index && i < insts.size();
         ++i) {
        current_pc = i < cfg.index_to_pc.size() ? cfg.index_to_pc[i] : 0;
        TranslateInstruction(insts[i]);
    }

    // The phi of a successor takes this block's current value for the variable.
    for (const Cfg::Edge& edge : machine_block.succ) {
        if (edge.target == Cfg::NoBlock || edge.target >= program.block_of_cfg.size()) {
            continue;
        }
        const u32 target = program.block_of_cfg[edge.target];
        if (target == NoBlock) {
            continue;
        }
        for (Phi& phi : program.blocks[target].phis) {
            phi.incoming[cfg_block] = EnsureType(ValueOfVar(phi.var), phi.type);
        }
    }

    for (const u32 child : dom_children[cfg_block]) {
        RenameBlock(child);
    }

    while (changes.size() > change_mark) {
        const auto [var, previous_size] = changes.back();
        changes.pop_back();
        stacks[var].resize(previous_size);
    }
    block = nullptr;
}

void Emitter::FinishPhis() {
    for (Block& ir_block : program.blocks) {
        for (Phi& phi : ir_block.phis) {
            for (u32& incoming : phi.incoming) {
                if (incoming == NoValue) {
                    incoming = program.Undef(phi.type, phi.uniform);
                }
            }
        }
    }
}

void Emitter::Run() {
    dom_children.assign(cfg.blocks.size(), {});
    for (u32 b = 0; b < cfg.blocks.size(); ++b) {
        if (!cfg.IsReachable(b) || b == cfg.entry) {
            continue;
        }
        const u32 parent = dominators.idom[b];
        if (parent < dom_children.size() && parent != b) {
            dom_children[parent].push_back(b);
        }
    }
    if (cfg.entry < cfg.blocks.size()) {
        RenameBlock(cfg.entry);
    }
    FinishPhis();
}

} // namespace GcnV2::Ir
