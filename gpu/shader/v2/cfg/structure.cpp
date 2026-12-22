// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: structuring entry point; chooses the tree or the state-machine fallback.
#include "shader/v2/cfg/structure.h"

#include <utility>

#include "shader/v2/cfg/structure_internal.h"

namespace GcnV2::Cfg {

bool Structure(const Program& program, const Dominators& dominators, const LoopInfo& loops,
               Tree& out, StructureError* error) {
    out = Tree{};
    out.root = Node{NodeKind::Sequence};
    out.irreducible = loops.irreducible_sccs != 0;
    StructureStats stats;
    std::string reason;
    bool structured = false;
    if (!out.irreducible) {
        structured =
            BuildStructured(program, dominators, loops, out.root, stats, reason);
    } else {
        reason = "irreducible control flow";
    }
    if (structured) {
        out.ifs = stats.ifs;
        out.loops = stats.loops;
        out.breaks = stats.breaks;
        out.continues = stats.continues;
        return true;
    }

    out.root = Node{NodeKind::Sequence};
    out.fallback = true;
    out.fallback_reason = reason.empty() ? "not structured" : std::move(reason);
    BuildStateMachine(program, out.root);
    out.state_machines = 1;
    if (error != nullptr && program.blocks.empty()) {
        error->message = "empty program";
    }
    return true;
}

} // namespace GcnV2::Cfg
