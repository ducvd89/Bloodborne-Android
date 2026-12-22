// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: recursive structuring by immediate post-dominators and natural loops.
#include "shader/v2/cfg/structure_internal.h"

#include <utility>

namespace GcnV2::Cfg {

namespace {

using GcnV2::Inst;

class Builder {
public:
    /// `rotated_headers`: a conditional in a loop may take a guard's continuation as its merge
    /// (LoopMerge). Only a retry after the plain structuring failed uses it, so a program that
    /// structured before keeps exactly its old tree (inFAMOUS 204f45fe changed shape otherwise).
    Builder(const Program& program_, const Dominators& dominators_, const LoopInfo& loops_,
            bool rotated_headers_ = false)
        : program{program_}, dominators{dominators_}, loops{loops_},
          visited(program_.blocks.size(), 0), rotated_headers{rotated_headers_} {}

    [[nodiscard]] bool Build(Node& root) {
        return BuildRegion(program.entry, program.exit, NoBlock, root);
    }

    [[nodiscard]] const std::string& Reason() const {
        return reason;
    }
    [[nodiscard]] const StructureStats& Stats() const {
        return stats;
    }

private:
    [[nodiscard]] bool Fail(u32 block, std::string message) {
        if (reason.empty()) {
            reason = block == NoBlock ? std::move(message)
                                      : "block " + std::to_string(block) + ": " + message;
        }
        return false;
    }

    [[nodiscard]] bool InLoop(u32 loop, u32 block) const {
        return loops.Contains(loop, block);
    }

    /// An edge that ends the current arm of a branch: a break to the loop merge, a continue to
    /// the header, or the program exit. Such an arm never reaches the selection's merge.
    [[nodiscard]] bool LeavesLoop(u32 loop, u32 target) const {
        const Loop& info = loops.loops[loop];
        return target == info.header || target == info.merge ||
               target >= program.blocks.size() || !InLoop(loop, target);
    }

    /// A guard block: inside the loop, entered before the body, whose only non-leaving
    /// successor is `continuation`. The rotated GCN loop header
    /// (`if (c1) body else if (c2) break else body`) has one.
    [[nodiscard]] bool GuardContinuation(u32 loop, u32 block, u32& continuation) const {
        const Loop& info = loops.loops[loop];
        if (block == info.header || block >= program.blocks.size() || !InLoop(loop, block)) {
            return false;
        }
        bool leaves = false;
        u32 inside = NoBlock;
        for (const Edge& edge : program.blocks[block].succ) {
            const u32 target = edge.target == NoBlock ? program.exit : edge.target;
            if (LeavesLoop(loop, target)) {
                leaves = true;
                continue;
            }
            if (inside != NoBlock) {
                return false;
            }
            inside = target;
        }
        continuation = inside;
        return leaves && inside != NoBlock;
    }

    /// A guard the loop header enters directly: the header branches to it, and one of its
    /// arms leaves the loop while the other continues to the body. Its selection merge is
    /// that continuation, not the global post-dominator (the loop merge).
    [[nodiscard]] bool HeaderGuard(u32 loop, u32 block, u32& continuation) const {
        const Loop& info = loops.loops[loop];
        // Only a branch at the header makes a block its guard; a header with one successor
        // enters the body directly.
        if (program.blocks[info.header].succ.size() != 2 ||
            !GuardContinuation(loop, block, continuation)) {
            return false;
        }
        for (const Edge& edge : program.blocks[info.header].succ) {
            if ((edge.target == NoBlock ? program.exit : edge.target) == block) {
                return true;
            }
        }
        return false;
    }

    /// Whether `target` is reachable from `from` without taking a break or continue edge. A
    /// rotated loop header's other arm reaches the body directly, not the guard.
    [[nodiscard]] bool ReachesWithoutLeaving(u32 loop, u32 from, u32 target) const {
        if (from == target) {
            return true;
        }
        if (from >= program.blocks.size() || !InLoop(loop, from)) {
            return false;
        }
        std::vector<u8> seen(program.blocks.size(), 0);
        std::vector<u32> work{from};
        seen[from] = 1;
        while (!work.empty()) {
            const u32 node = work.back();
            work.pop_back();
            for (const Edge& edge : program.blocks[node].succ) {
                const u32 next = edge.target == NoBlock ? program.exit : edge.target;
                if (LeavesLoop(loop, next)) {
                    continue;
                }
                if (next == target) {
                    return true;
                }
                if (next < seen.size() && seen[next] == 0) {
                    seen[next] = 1;
                    work.push_back(next);
                }
            }
        }
        return false;
    }

    /// The selection merge of a conditional inside a loop. The global post-dominator is the
    /// merge of the whole loop whenever the exit or the back edge is on the other arm, but a
    /// break/continue arm never reaches the selection merge: the other arm's continuation is
    /// the structured merge. A rotated GCN loop header (`if (c1) body else if (c2) break else
    /// body`) otherwise names the guard block as its merge; the body is then reached from the
    /// guard after it was already emitted for the taken arm and the whole program falls back to
    /// the state machine.
    [[nodiscard]] u32 LoopMerge(u32 block, u32 merge, u32 loop) const {
        const Loop& info = loops.loops[loop];
        if (program.blocks[block].succ.size() != 2) {
            return merge;
        }
        const Block& cond = program.blocks[block];
        const u32 a = cond.succ[0].target == NoBlock ? program.exit : cond.succ[0].target;
        const u32 b = cond.succ[1].target == NoBlock ? program.exit : cond.succ[1].target;
        const bool merge_inside = merge < program.blocks.size() && merge != info.header &&
                                  merge != info.merge && InLoop(loop, merge);
        u32 continuation = NoBlock;
        // 7: taken 9 (body), fallthrough 8 (guard: break to the merge or 9). pd[7] is 8
        // because every exit passes through it. The structured merge is the body: the guard's
        // continuation. It does not apply when the other arm itself reaches the guard (a
        // plain if/else that joins at its fallthrough block).
        if (block == info.header) {
            if (GuardContinuation(loop, a, continuation) && continuation == b &&
                !ReachesWithoutLeaving(loop, b, a)) {
                return b;
            }
            if (GuardContinuation(loop, b, continuation) && continuation == a &&
                !ReachesWithoutLeaving(loop, a, b)) {
                return a;
            }
            return merge;
        }
        // The header's guard is emitted from the header's first arm; its own pd is the loop
        // merge, but that arm breaks and never reaches it.
        if (!merge_inside && HeaderGuard(loop, block, continuation)) {
            return continuation;
        }
        return merge;
    }

    [[nodiscard]] bool EmitStop(u32 stop, u32 loop, Node& out) {
        if (stop == program.exit) {
            out.children.push_back(Node{NodeKind::Exit});
            return true;
        }
        if (loop != NoBlock) {
            const Loop& info = loops.loops[loop];
            if (stop == info.header) {
                out.children.push_back(Node{NodeKind::Continue});
                ++stats.continues;
                return true;
            }
            if (stop == info.merge) {
                out.children.push_back(Node{NodeKind::Break});
                ++stats.breaks;
                return true;
            }
        }
        return true; // an internal merge: the branch falls through to it
    }

    [[nodiscard]] bool BuildLoop(u32 header, u32 stop, u32 outer_loop, Node& out) {
        const u32 index = loops.header_loop[header];
        const Loop& info = loops.loops[index];
        if (!info.simple) {
            return Fail(header, "loop is not single-entry or has several exit targets");
        }
        if (info.merge == NoBlock || visited[header] != 0) {
            return Fail(header, "loop header is already structured");
        }
        visited[header] = 1;
        Node loop_node{NodeKind::Loop};
        loop_node.header = header;
        loop_node.merge = info.merge;
        loop_node.block = header;
        loop_node.divergent = info.divergent;
        Node body{NodeKind::Sequence};
        Node header_block{NodeKind::Block};
        header_block.block = header;
        header_block.divergent = program.blocks[header].divergent;
        body.children.push_back(std::move(header_block));
        if (!BuildSuccessors(header, header, index, body)) {
            return false;
        }
        for (const u32 block : info.blocks) {
            if (block < visited.size() && visited[block] == 0) {
                return Fail(block, "loop block was not reached by the structured body");
            }
        }
        loop_node.children.push_back(std::move(body));
        out.children.push_back(std::move(loop_node));
        ++stats.loops;
        return BuildRegion(info.merge, stop, outer_loop, out);
    }

    [[nodiscard]] bool BuildRegion(u32 entry, u32 stop, u32 loop, Node& out) {
        if (entry == program.exit) {
            out.children.push_back(Node{NodeKind::Exit});
            return true;
        }
        if (entry == stop) {
            return EmitStop(stop, loop, out);
        }
        if (entry >= program.blocks.size()) {
            return Fail(entry, "block is out of range");
        }
        if (loop != NoBlock) {
            const Loop& info = loops.loops[loop];
            if (entry == info.header) {
                out.children.push_back(Node{NodeKind::Continue});
                ++stats.continues;
                return true;
            }
            if (!InLoop(loop, entry)) {
                if (entry == info.merge) {
                    out.children.push_back(Node{NodeKind::Break});
                    ++stats.breaks;
                    return true;
                }
                return Fail(entry, "edge leaves the loop at a block other than its merge");
            }
        }
        if (visited[entry] != 0) {
            return Fail(entry, "block is reached twice");
        }
        if (loops.IsHeader(entry)) {
            return BuildLoop(entry, stop, loop, out);
        }
        visited[entry] = 1;
        Node block{NodeKind::Block};
        block.block = entry;
        block.divergent = program.blocks[entry].divergent;
        out.children.push_back(std::move(block));
        return BuildSuccessors(entry, stop, loop, out);
    }

    [[nodiscard]] bool BuildSuccessors(u32 block, u32 stop, u32 loop, Node& out) {
        const Block& info = program.blocks[block];
        if (info.succ.empty()) {
            out.children.push_back(Node{NodeKind::Exit});
            return true;
        }
        if (info.succ.size() == 1) {
            const u32 target =
                info.succ[0].target == NoBlock ? program.exit : info.succ[0].target;
            return BuildRegion(target, stop, loop, out);
        }
        if (info.succ.size() != 2) {
            return Fail(block, "more than two successors");
        }
        u32 merge = dominators.pd[block];
        if (merge == NoBlock || merge == block) {
            return Fail(block, "conditional block has no usable post-dominator");
        }
        if (loop != NoBlock && rotated_headers) {
            merge = LoopMerge(block, merge, loop);
        }
        Node if_node{NodeKind::If};
        if_node.block = block;
        if_node.merge = merge;
        if_node.cond = info.cond;
        if_node.divergent =
            info.divergent || info.succ[0].divergent || info.succ[1].divergent;
        Node then_node{NodeKind::Sequence};
        Node else_node{NodeKind::Sequence};
        const u32 taken =
            info.succ[0].target == NoBlock ? program.exit : info.succ[0].target;
        const u32 fallthrough =
            info.succ[1].target == NoBlock ? program.exit : info.succ[1].target;
        if (!BuildRegion(taken, merge, loop, then_node)) {
            return false;
        }
        if (!BuildRegion(fallthrough, merge, loop, else_node)) {
            return false;
        }
        if_node.children.push_back(std::move(then_node));
        if_node.children.push_back(std::move(else_node));
        out.children.push_back(std::move(if_node));
        ++stats.ifs;

        if (loop != NoBlock) {
            const Loop& loop_info = loops.loops[loop];
            if (merge == loop_info.header || merge == loop_info.merge) {
                return true;
            }
            if (!InLoop(loop, merge)) {
                return Fail(merge, "if merge leaves the loop");
            }
            if (merge == stop) {
                return true;
            }
            return BuildRegion(merge, stop, loop, out);
        }
        if (merge == program.exit || merge == stop) {
            return true;
        }
        return BuildRegion(merge, stop, NoBlock, out);
    }

    const Program& program;
    const Dominators& dominators;
    const LoopInfo& loops;
    std::vector<u8> visited;
    bool rotated_headers = false;
    StructureStats stats;
    std::string reason;
};

} // namespace

bool BuildStructured(const Program& program, const Dominators& dominators, const LoopInfo& loops,
                     Node& root, StructureStats& stats, std::string& reason) {
    root = Node{NodeKind::Sequence};
    Builder builder{program, dominators, loops};
    if (builder.Build(root)) {
        stats = builder.Stats();
        return true;
    }
    // A rotated loop header (Bloodborne 42f2a521) reaches its body twice with the plain merges:
    // retry with LoopMerge before the state machine.
    root = Node{NodeKind::Sequence};
    Builder rotated{program, dominators, loops, true};
    if (rotated.Build(root)) {
        stats = rotated.Stats();
        return true;
    }
    reason = builder.Reason();
    return false;
}

} // namespace GcnV2::Cfg
