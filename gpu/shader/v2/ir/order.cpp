// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/build.h"

#include <algorithm>

namespace GcnV2::Ir {

namespace {

void Visit(const Cfg::Program& cfg, const Cfg::Node& node, std::vector<u8>& seen,
           std::vector<u32>& order, bool& fallback) {
    switch (node.kind) {
    case Cfg::NodeKind::Sequence:
        for (const Cfg::Node& child : node.children) {
            Visit(cfg, child, seen, order, fallback);
        }
        break;
    case Cfg::NodeKind::Block:
        if (node.block < seen.size() && cfg.IsReachable(node.block)) {
            if (seen[node.block] != 0) {
                fallback = true;
                return;
            }
            seen[node.block] = 1;
            order.push_back(node.block);
        }
        break;
    case Cfg::NodeKind::If:
        for (const Cfg::Node& child : node.children) {
            Visit(cfg, child, seen, order, fallback);
        }
        break;
    case Cfg::NodeKind::Loop:
        // BuildLoop emits the header as the first Block of the body; loop.block repeats it.
        for (const Cfg::Node& child : node.children) {
            Visit(cfg, child, seen, order, fallback);
        }
        break;
    case Cfg::NodeKind::StateMachine:
        for (const Cfg::StateCase& state : node.cases) {
            if (state.block < seen.size() && cfg.IsReachable(state.block)) {
                if (seen[state.block] != 0) {
                    fallback = true;
                    continue;
                }
                seen[state.block] = 1;
                order.push_back(state.block);
            }
        }
        break;
    case Cfg::NodeKind::Break:
    case Cfg::NodeKind::Continue:
    case Cfg::NodeKind::Exit:
        break;
    }
}

} // namespace

void CollectBlockOrder(const Cfg::Program& cfg, const Cfg::Tree& tree, std::vector<u32>& order,
                       bool* fallback) {
    order.clear();
    bool failed = tree.fallback;
    std::vector<u8> seen(cfg.blocks.size(), 0);
    Visit(cfg, tree.root, seen, order, failed);
    // The step-2 verifier guarantees exact coverage; keep the IR builder total if a caller
    // handed it a partial tree by appending the rest in CFG order.
    for (u32 b = 0; b < cfg.blocks.size(); ++b) {
        if (cfg.IsReachable(b) && seen[b] == 0) {
            seen[b] = 1;
            order.push_back(b);
            failed = true;
        }
    }
    if (fallback != nullptr) {
        *fallback = failed;
    }
}

} // namespace GcnV2::Ir
