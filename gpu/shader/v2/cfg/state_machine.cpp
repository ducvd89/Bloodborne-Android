// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the whole-function state machine used when the CFG does not fit the
// structured tree (irreducible SCCs, several loop exits, shared code on two branches).
#include "shader/v2/cfg/structure_internal.h"

#include <utility>

namespace GcnV2::Cfg {

void BuildStateMachine(const Program& program, Node& root) {
    Node machine{NodeKind::StateMachine};
    machine.block = program.entry;
    for (u32 b = 0; b < program.blocks.size(); ++b) {
        if (!program.IsReachable(b)) {
            continue;
        }
        const Block& block = program.blocks[b];
        StateCase state;
        state.block = b;
        state.cond = block.cond;
        state.divergent = block.divergent;
        if (block.succ.size() == 1) {
            state.next_taken =
                block.succ[0].target == NoBlock ? NoBlock : block.succ[0].target;
        } else if (block.succ.size() >= 2) {
            state.conditional = true;
            state.next_taken =
                block.succ[0].target == NoBlock ? NoBlock : block.succ[0].target;
            state.next_fallthrough =
                block.succ[1].target == NoBlock ? NoBlock : block.succ[1].target;
            state.divergent = state.divergent || block.succ[0].divergent ||
                              block.succ[1].divergent;
        }
        machine.cases.push_back(state);
    }
    root.children.push_back(std::move(machine));
}

} // namespace GcnV2::Cfg
