// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/dominance.h"

#include <algorithm>

namespace GcnV2::Ir {

void ComputeDominanceFrontier(const Cfg::Program& cfg, const Cfg::Dominators& dominators,
                              std::vector<std::vector<u32>>& frontier) {
    frontier.assign(cfg.blocks.size(), {});
    for (u32 b = 0; b < cfg.blocks.size(); ++b) {
        if (dominators.reachable[b] == 0 || cfg.blocks[b].pred.size() < 2) {
            continue;
        }
        for (const u32 pred : cfg.blocks[b].pred) {
            if (pred >= cfg.blocks.size() || dominators.reachable[pred] == 0) {
                continue;
            }
            u32 runner = pred;
            u32 guard = 0;
            while (runner != Cfg::NoBlock && runner != dominators.idom[b] &&
                   guard++ <= cfg.blocks.size()) {
                auto& list = frontier[runner];
                if (std::find(list.begin(), list.end(), b) == list.end()) {
                    list.push_back(b);
                }
                const u32 next = dominators.idom[runner];
                if (next == runner) {
                    break;
                }
                runner = next;
            }
        }
    }
}

} // namespace GcnV2::Ir
