// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: natural loops and their merge blocks.
#include "shader/v2/cfg/natural_loops.h"

#include <algorithm>
#include <map>

namespace GcnV2::Cfg {

namespace {

u32 LcaPostdominator(const Dominators& dominators, u32 a, u32 b) {
    const auto known = [&dominators](u32 node) {
        return node < dominators.pd.size() && dominators.pd[node] != NoBlock &&
               dominators.post_reachable[node] != 0;
    };
    if (!known(a) || !known(b)) {
        return NoBlock;
    }
    while (dominators.pd_depth[a] > dominators.pd_depth[b]) {
        a = dominators.pd[a];
    }
    while (dominators.pd_depth[b] > dominators.pd_depth[a]) {
        b = dominators.pd[b];
    }
    while (a != b) {
        a = dominators.pd[a];
        b = dominators.pd[b];
    }
    return a;
}

} // namespace

void FindNaturalLoops(const Program& program, const Dominators& dominators, LoopInfo& out) {
    const u32 n = u32(program.blocks.size());
    std::map<u32, std::vector<u8>> merged;
    for (u32 b = 0; b < n; ++b) {
        if (dominators.reachable[b] == 0) {
            continue;
        }
        for (const Edge& edge : program.blocks[b].succ) {
            const u32 header = edge.target;
            if (header >= n || dominators.reachable[header] == 0 ||
                !dominators.Dominates(header, b)) {
                continue;
            }
            ++out.back_edges;
            std::vector<u8>& body = merged[header];
            if (body.empty()) {
                body.assign(n, 0);
            }
            body[header] = 1;
            std::vector<u32> stack{b};
            while (!stack.empty()) {
                const u32 node = stack.back();
                stack.pop_back();
                if (body[node] != 0) {
                    continue;
                }
                body[node] = 1;
                for (const u32 pred : program.blocks[node].pred) {
                    if (pred < n && pred != header && dominators.reachable[pred] != 0) {
                        stack.push_back(pred);
                    }
                }
            }
        }
    }

    for (auto& [header, body] : merged) {
        Loop loop;
        loop.header = header;
        for (u32 b = 0; b < n; ++b) {
            if (body[b] != 0) {
                loop.blocks.push_back(b);
            }
        }
        std::vector<u32> exits;
        for (const u32 b : loop.blocks) {
            for (const Edge& edge : program.blocks[b].succ) {
                const u32 target = edge.target == NoBlock ? program.exit : edge.target;
                const bool inside = target < n && body[target] != 0;
                if (!inside) {
                    exits.push_back(target);
                }
            }
        }
        loop.merge = exits.empty() ? program.exit : exits.front();
        bool simple = true;
        for (const u32 target : exits) {
            if (loop.merge != target) {
                const u32 lca = LcaPostdominator(dominators, loop.merge, target);
                if (lca == NoBlock) {
                    simple = false;
                    break;
                }
                loop.merge = lca;
            }
        }
        if (loop.merge == NoBlock || (loop.merge < n && body[loop.merge] != 0)) {
            loop.merge = program.exit;
            simple = false;
        }
        for (const u32 target : exits) {
            if (target != loop.merge) {
                simple = false;
            }
        }
        for (const u32 b : loop.blocks) {
            if (!dominators.Dominates(header, b)) {
                simple = false;
            }
            if (program.blocks[b].divergent) {
                loop.divergent = true;
            }
        }
        loop.simple = simple;
        const u32 index = u32(out.loops.size());
        out.loops.push_back(std::move(loop));
        out.header_loop[header] = index;
    }
}

} // namespace GcnV2::Cfg
