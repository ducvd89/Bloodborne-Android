// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: recursive structuring by immediate post-dominators and natural loops.
#include "shader/v2/cfg/structure_internal.h"

#include <utility>

namespace GcnV2::Cfg {

namespace {

using GcnV2::Inst;

class Builder {
public:
    Builder(const Program& program_, const Dominators& dominators_, const LoopInfo& loops_)
        : program{program_}, dominators{dominators_}, loops{loops_},
          visited(program_.blocks.size(), 0) {}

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
        const u32 merge = dominators.pd[block];
        if (merge == NoBlock || merge == block) {
            return Fail(block, "conditional block has no usable post-dominator");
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
    StructureStats stats;
    std::string reason;
};

} // namespace

bool BuildStructured(const Program& program, const Dominators& dominators, const LoopInfo& loops,
                     Node& root, StructureStats& stats, std::string& reason) {
    root = Node{NodeKind::Sequence};
    Builder builder{program, dominators, loops};
    if (!builder.Build(root)) {
        reason = builder.Reason();
        return false;
    }
    stats = builder.Stats();
    return true;
}

} // namespace GcnV2::Cfg
