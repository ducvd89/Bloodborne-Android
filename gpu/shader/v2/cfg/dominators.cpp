// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: iterative dominator and post-dominator trees (Cooper-Harvey-Kennedy).
#include "shader/v2/cfg/dominators.h"

#include <algorithm>

namespace GcnV2::Cfg {

namespace {

using Graph = std::vector<std::vector<u32>>;

void AddExitEdges(const Program& program, Graph& succ) {
    const u32 exit = program.exit;
    for (u32 b = 0; b < program.blocks.size(); ++b) {
        for (const Edge& edge : program.blocks[b].succ) {
            const u32 target = edge.target == NoBlock ? exit : edge.target;
            if (target < succ.size()) {
                succ[b].push_back(target);
            }
        }
        if (program.blocks[b].succ.empty()) {
            succ[b].push_back(exit);
        }
    }
}

/// The immediate dominator of every node reachable from `entry`, plus the tree depth. The
/// algorithm intersects already-known dominators over the reverse postorder until stable.
void ComputeIdom(const Graph& succ, u32 entry, std::vector<u32>& idom,
                  std::vector<u32>& depth, std::vector<u8>& reachable) {
    const u32 n = u32(succ.size());
    idom.assign(n, NoBlock);
    depth.assign(n, 0);
    reachable.assign(n, 0);
    if (n == 0 || entry >= n) {
        return;
    }

    Graph pred(n);
    for (u32 u = 0; u < n; ++u) {
        for (const u32 v : succ[u]) {
            pred[v].push_back(u);
        }
    }

    // Iterative DFS postorder; the reverse of it is the reverse postorder.
    std::vector<u32> post;
    post.reserve(n);
    std::vector<u8> seen(n, 0);
    struct Frame {
        u32 node;
        u32 next;
    };
    std::vector<Frame> stack{{entry, 0}};
    seen[entry] = 1;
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
    std::vector<u32> rpo(post.rbegin(), post.rend());
    std::vector<u32> rpo_number(n, NoBlock);
    for (u32 i = 0; i < rpo.size(); ++i) {
        rpo_number[rpo[i]] = i;
    }
    idom[entry] = entry;
    const auto intersect = [&idom, &rpo_number](u32 a, u32 b) {
        while (a != b) {
            while (rpo_number[a] > rpo_number[b]) {
                a = idom[a];
            }
            while (rpo_number[b] > rpo_number[a]) {
                b = idom[b];
            }
        }
        return a;
    };
    bool changed = true;
    while (changed) {
        changed = false;
        for (const u32 b : rpo) {
            if (b == entry) {
                continue;
            }
            u32 new_idom = NoBlock;
            for (const u32 p : pred[b]) {
                if (idom[p] == NoBlock) {
                    continue;
                }
                new_idom = new_idom == NoBlock ? p : intersect(p, new_idom);
            }
            if (new_idom != NoBlock && idom[b] != new_idom) {
                idom[b] = new_idom;
                changed = true;
            }
        }
    }
    depth[entry] = 0;
    for (const u32 b : rpo) {
        if (b != entry && idom[b] != NoBlock) {
            depth[b] = depth[idom[b]] + 1;
        }
    }
    for (u32 b = 0; b < n; ++b) {
        reachable[b] = idom[b] != NoBlock ? 1 : 0;
    }
}

} // namespace

bool ComputeDominators(const Program& program, Dominators& out, DomError* error) {
    out = Dominators{};
    out.exit = program.exit;
    const u32 n = program.exit + 1; // the virtual exit is the last node
    Graph succ(n);
    AddExitEdges(program, succ);
    ComputeIdom(succ, program.entry, out.idom, out.depth, out.reachable);
    if (out.idom.size() != n) {
        if (error != nullptr) {
            error->message = "dominator node count mismatch";
        }
        return false;
    }

    Graph reverse(n);
    for (u32 u = 0; u < n; ++u) {
        for (const u32 v : succ[u]) {
            reverse[v].push_back(u);
        }
    }
    std::vector<u32> idom_reverse;
    ComputeIdom(reverse, program.exit, idom_reverse, out.pd_depth, out.post_reachable);
    out.pd.assign(n, NoBlock);
    if (idom_reverse.size() == n) {
        for (u32 b = 0; b < n; ++b) {
            out.pd[b] = b == program.exit ? program.exit : idom_reverse[b];
        }
    }
    return true;
}

bool Dominators::Dominates(u32 a, u32 b) const {
    if (a >= idom.size() || b >= idom.size()) {
        return false;
    }
    if (a == b) {
        return true;
    }
    if (idom[b] == NoBlock || depth[b] < depth[a]) {
        return false;
    }
    while (b != a && b != NoBlock && depth[b] > depth[a]) {
        b = idom[b];
    }
    return b == a;
}

bool Dominators::PostDominates(u32 a, u32 b) const {
    if (a >= pd.size() || b >= pd.size()) {
        return false;
    }
    if (a == b) {
        return true;
    }
    if (pd[b] == NoBlock || pd_depth[b] < pd_depth[a]) {
        return false;
    }
    while (b != a && b != NoBlock && pd_depth[b] > pd_depth[a]) {
        b = pd[b];
    }
    return b == a;
}

} // namespace GcnV2::Cfg
