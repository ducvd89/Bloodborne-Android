// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: decoded GCN -> CFG -> structured tree -> SSA IR. `BuildIr`
// takes the products of step 2 (no recomputation, so a corpus run can reuse them);
// `BuildFromInstructions` is the convenience pipeline used by tests and small tools.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/isa.h"
#include "shader/v2/ir/program.h"

namespace GcnV2::Cfg {
struct ExecLiftInfo;
}

namespace GcnV2::Ir {

struct BuildError {
    u32 pc = 0;
    std::string message;
};

/// One IR block per leaf of the structured tree (Block nodes, state-machine cases), in the
/// order a structured emitter visits them. Any reachable block missing from the tree is
/// appended in CFG order and `fallback` is set (the step-2 verifier says this cannot happen).
void CollectBlockOrder(const Cfg::Program& cfg, const Cfg::Tree& tree, std::vector<u32>& order,
                       bool* fallback = nullptr);

/// Builds SSA over the given CFG/dominance/structured tree. Unknown ALU opcodes and memory
/// nodes do not fail the build: they become Opaque nodes and are counted in Program.
[[nodiscard]] bool BuildIr(std::span<const GcnV2::Inst> insts, const Cfg::Program& cfg,
                           const Cfg::Dominators& dominators, const Cfg::Tree& tree,
                           Program& out, BuildError* error = nullptr,
                           const Cfg::ExecLiftInfo* exec_lifts = nullptr);

/// Decode is done by the caller; this builds CFG, dominators, loops, EXEC analysis, the
/// structured tree and then the IR. Used by tests and by the synthetic-ALU checks.
[[nodiscard]] bool BuildFromInstructions(std::span<const GcnV2::Inst> insts, Program& out,
                                         BuildError* error = nullptr);

} // namespace GcnV2::Ir
