// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the CFG structured into a tree of if/else, loops with break/continue,
// and an explicit state machine for irreducible or otherwise unstructured regions. The tree is
// the input of the SPIR-V structured-control-flow emitter of a later step.
#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/loops.h"

namespace GcnV2::Cfg {

enum class NodeKind : u8 {
    Sequence,
    Block,
    If,
    Loop,
    Break,
    Continue,
    Exit,
    StateMachine,
};

struct StateCase {
    u32 block = NoBlock;
    u32 next_taken = NoBlock;     ///< NoBlock: leave the program
    u32 next_fallthrough = NoBlock;
    bool conditional = false;
    BranchCond cond = BranchCond::None;
    bool divergent = false;
};

struct Node {
    Node() = default;
    explicit Node(NodeKind kind_) : kind(kind_) {}

    NodeKind kind = NodeKind::Sequence;
    u32 block = NoBlock;   ///< Block: the block; StateMachine: the entry block
    u32 header = NoBlock;  ///< Loop
    u32 merge = NoBlock;   ///< Loop: after the loop
    BranchCond cond = BranchCond::None;
    bool divergent = false;
    std::vector<Node> children; ///< If: then, else; Loop: body; Sequence: statements
    std::vector<StateCase> cases;
};

struct Tree {
    Node root;
    bool fallback = false;
    bool irreducible = false;
    std::string fallback_reason;
    u32 ifs = 0;
    u32 loops = 0;
    u32 breaks = 0;
    u32 continues = 0;
    u32 state_machines = 0;
};

struct StructureError {
    u32 block = NoBlock;
    std::string message;
};

/// Structures the CFG. Reducible graphs with single-entry loops become If/Loop trees; any
/// failure (multiple loop exits, shared code reached twice, irreducible SCC) discards the tree
/// and emits one state machine over the whole function, so every reachable block appears exactly
/// once. Returns false only when the input program itself is unusable.
[[nodiscard]] bool Structure(const Program& program, const Dominators& dominators,
                             const LoopInfo& loops, Tree& out, StructureError* error = nullptr);

} // namespace GcnV2::Cfg
