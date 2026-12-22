// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: SCCs with several entries (irreducible flow) via iterative Kosaraju.
#include "shader/v2/cfg/scc.h"

#include <algorithm>

namespace GcnV2::Cfg {

namespace {

using Graph = std::vector<std::vector<u32>>;

void FindComponents(const Graph& succ, const std::vector<u8>& reachable, u32 entry,
                    std::vector<u32>& component, std::vector<std::vector<u32>>& nodes) {
    const u32 n = u32(succ.size());
    std::vector<u8> seen(n, 0);
    std::vector<u32> post;
    post.reserve(n);
    struct Frame {
        u32 node;
        u32 next;
    };
    for (u32 start = 0; start < n; ++start) {
        if (reachable[start] == 0 || seen[start] != 0) {
            continue;
        }
        std::vector<Frame> stack{{start, 0}};
        seen[start] = 1;
        while (!stack.empty()) {
            Frame& frame = stack.back();
            if (frame.next < succ[frame.node].size()) {
                const u32 next = succ[frame.node][frame.next++];
                if (seen[next] == 0) {
                    seen[next] = 1;
                    stack.push_back(Frame{next, 0});
                }
            } else {
                post.push_back(frame.node);
                stack.pop_back();
            }
        }
    }

    Graph reverse(n);
    for (u32 u = 0; u < n; ++u) {
        for (const u32 v : succ[u]) {
            reverse[v].push_back(u);
        }
    }
    component.assign(n, NoBlock);
    nodes.clear();
    std::vector<u32> stack;
    for (auto it = post.rbegin(); it != post.rend(); ++it) {
        const u32 start = *it;
        if (component[start] != NoBlock) {
            continue;
        }
        const u32 id = u32(nodes.size());
        nodes.push_back({});
        stack.push_back(start);
        component[start] = id;
        while (!stack.empty()) {
            const u32 node = stack.back();
            stack.pop_back();
            nodes[id].push_back(node);
            for (const u32 pred : reverse[node]) {
                if (component[pred] == NoBlock) {
                    component[pred] = id;
                    stack.push_back(pred);
                }
            }
        }
    }
    (void)entry;
}

} // namespace

void MarkIrreducibleSccs(const Program& program, const Dominators& dominators,
                         std::vector<u8>& irreducible, u32& count) {
    const u32 n = u32(program.blocks.size());
    irreducible.assign(n, 0);
    count = 0;
    if (n == 0) {
        return;
    }
    Graph succ(n);
    for (u32 b = 0; b < n; ++b) {
        if (dominators.reachable.size() <= b || dominators.reachable[b] == 0) {
            continue;
        }
        for (const Edge& edge : program.blocks[b].succ) {
            if (edge.target < n) {
                succ[b].push_back(edge.target);
            }
        }
    }
    std::vector<u32> component;
    std::vector<std::vector<u32>> nodes;
    FindComponents(succ, dominators.reachable, program.entry, component, nodes);
    for (const std::vector<u32>& scc : nodes) {
        bool self_loop = false;
        for (const u32 node : scc) {
            for (const u32 next : succ[node]) {
                if (next == node) {
                    self_loop = true;
                }
            }
        }
        if (scc.size() == 1 && !self_loop) {
            continue;
        }
        u32 entries = 0;
        for (const u32 node : scc) {
            bool is_entry = node == program.entry;
            for (const u32 pred : program.blocks[node].pred) {
                if (pred < n && dominators.reachable[pred] != 0 &&
                    component[pred] != component[node]) {
                    is_entry = true;
                }
            }
            if (is_entry) {
                ++entries;
            }
        }
        if (entries > 1) {
            ++count;
            for (const u32 node : scc) {
                irreducible[node] = 1;
            }
        }
    }
}

} // namespace GcnV2::Cfg
