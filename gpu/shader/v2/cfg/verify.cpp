// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: tree coverage and reference validation.
#include "shader/v2/cfg/verify.h"

#include <algorithm>

namespace GcnV2::Cfg {

namespace {

void RecordBlock(const Program& program, u32 block, Coverage& coverage, std::string& error) {
    if (block >= program.blocks.size()) {
        if (error.empty()) {
            error = "tree refers to a block out of range";
        }
        return;
    }
    ++coverage.count[block];
}

void ValidateState(const Program& program, const StateCase& state, std::string& error) {
    if (state.block >= program.blocks.size()) {
        return;
    }
    const Block& block = program.blocks[state.block];
    if (block.succ.size() > 2) {
        if (error.empty()) {
            error = "state machine block has more than two successors";
        }
        return;
    }
    u32 expected_taken = NoBlock;
    u32 expected_fallthrough = NoBlock;
    if (block.succ.size() >= 1) {
        expected_taken =
            block.succ[0].target == NoBlock ? NoBlock : block.succ[0].target;
    }
    if (block.succ.size() == 2) {
        expected_fallthrough =
            block.succ[1].target == NoBlock ? NoBlock : block.succ[1].target;
    }
    const bool conditional = block.succ.size() == 2;
    if (state.conditional != conditional || state.next_taken != expected_taken ||
        state.next_fallthrough != expected_fallthrough || state.cond != block.cond) {
        if (error.empty()) {
            error = "state machine transition does not match the block";
        }
    }
}

void Walk(const Node& node, const Program& program, u32 depth, u32 loop_depth,
          Coverage& coverage, std::string& error) {
    coverage.max_depth = std::max(coverage.max_depth, depth);
    switch (node.kind) {
    case NodeKind::Sequence:
        for (const Node& child : node.children) {
            Walk(child, program, depth + 1, loop_depth, coverage, error);
        }
        break;
    case NodeKind::Block:
        if (!node.children.empty() && error.empty()) {
            error = "a block node has children";
        }
        RecordBlock(program, node.block, coverage, error);
        for (const Node& child : node.children) {
            Walk(child, program, depth + 1, loop_depth, coverage, error);
        }
        break;
    case NodeKind::If:
        if (node.children.size() != 2 && error.empty()) {
            error = "an if node does not have two branches";
        }
        for (const Node& child : node.children) {
            Walk(child, program, depth + 1, loop_depth, coverage, error);
        }
        break;
    case NodeKind::Loop:
        if (node.children.size() != 1 && error.empty()) {
            error = "a loop node does not have one body";
        }
        for (const Node& child : node.children) {
            Walk(child, program, depth + 1, loop_depth + 1, coverage, error);
        }
        break;
    case NodeKind::StateMachine:
        if (node.block != NoBlock && node.block != program.entry && error.empty()) {
            error = "state machine entry is not the program entry";
        }
        for (const StateCase& state : node.cases) {
            RecordBlock(program, state.block, coverage, error);
            ValidateState(program, state, error);
        }
        break;
    case NodeKind::Break:
    case NodeKind::Continue:
        if (loop_depth == 0 && error.empty()) {
            error = "break/continue outside a loop";
        }
        break;
    case NodeKind::Exit:
        break;
    }
}

} // namespace

bool VerifyTree(const Program& program, const Tree& tree, Coverage& out, std::string* error) {
    out = Coverage{};
    out.count.assign(program.blocks.size(), 0);
    std::string message;
    Walk(tree.root, program, 0, 0, out, message);
    for (u32 b = 0; b < program.blocks.size(); ++b) {
        if (program.IsReachable(b)) {
            if (out.count[b] == 0) {
                ++out.missing;
            } else {
                ++out.covered;
                if (out.count[b] > 1) {
                    out.duplicates += out.count[b] - 1;
                }
            }
        } else if (out.count[b] != 0 && message.empty()) {
            message = "tree contains an unreachable block";
        }
    }
    out.ok = message.empty() && out.missing == 0 && out.duplicates == 0;
    if (error != nullptr && !out.ok) {
        *error = message.empty() ? "tree does not cover the CFG exactly once" : message;
    }
    return out.ok;
}

} // namespace GcnV2::Cfg
