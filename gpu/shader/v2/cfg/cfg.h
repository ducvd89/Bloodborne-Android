// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the control flow graph of a decoded GCN program. A block is the linear
// range between branch targets (and the instruction after a branch). Scalar branches, indirect
// s_setpc/s_getpc jumps, s_swappc calls and EXEC divergence are first-class here; no part of this
// module includes the old shadPS4 frontend.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/decode/isa.h"

namespace GcnV2::Cfg {

inline constexpr u32 NoBlock = 0xFFFFFFFFu;

/// Why a block ends.
enum class BranchCond : u8 {
    None,
    Scc0,
    Scc1,
    Vccz,
    Vccnz,
    Execz,
    Execnz,
    LaneTrue,  ///< lifted per-lane branch: taken (succ[0]) when lane predicate is true
    LaneFalse, ///< lifted per-lane branch: taken (succ[0]) when lane predicate is false
    Indirect, ///< s_setpc/s_swappc without a statically known target
    End,      ///< s_endpgm (or the end of the code)
};

enum class EdgeKind : u8 {
    Fallthrough,      ///< the next block in address order
    Taken,            ///< an unconditional branch, or the only target of a conditional one
    ConditionalTrue,  ///< the taken target of a conditional branch
    ConditionalFalse, ///< its fallthrough target
    Indirect,         ///< a target this module could not resolve
    End,              ///< the program ends here (target is NoBlock)
};

/// An edge; `target == NoBlock` means the program ends.
struct Edge {
    u32 target = NoBlock;
    EdgeKind kind = EdgeKind::End;
    bool divergent = false; ///< the condition depends on VCC/EXEC (per-lane), not on SCC
};

struct Block {
    u32 begin_pc = 0;
    u32 end_pc = 0;
    u32 begin_index = 0;
    u32 end_index = 0;
    std::vector<Edge> succ;
    std::vector<u32> pred;
    BranchCond cond = BranchCond::None;
    bool divergent = false;    ///< entered with EXEC narrowed by a preceding scope
    bool exec_write = false;   ///< writes EXEC
    bool exec_restore = false; ///< its last EXEC write restores a saved mask / all lanes
    bool unreachable = false;
};

/// The flow instructions met while building (the corpus table of cfg-check).
struct FlowCounts {
    u32 s_branch = 0;
    u32 s_cbranch_scc0 = 0;
    u32 s_cbranch_scc1 = 0;
    u32 s_cbranch_vccz = 0;
    u32 s_cbranch_vccnz = 0;
    u32 s_cbranch_execz = 0;
    u32 s_cbranch_execnz = 0;
    u32 s_setpc = 0;
    u32 s_getpc = 0;
    u32 s_swappc = 0;
    u32 s_endpgm = 0;
    u32 s_fork = 0;
    u32 unresolved_indirect = 0;
    u32 cmpx = 0;
    u32 saveexec = 0;
};

struct BuildError {
    u32 pc = 0;
    std::string message;
};

struct Program {
    std::vector<Block> blocks;
    u32 entry = 0;
    u32 exit = 0; ///< one past the last block; the virtual exit node
    std::vector<u32> index_to_pc; ///< instruction index -> byte address, plus the end of the code
    FlowCounts counts;
    u32 unreachable_blocks = 0;

    [[nodiscard]] bool IsReachable(u32 block) const {
        return block < blocks.size() && !blocks[block].unreachable;
    }
};

/// Splits `insts` into basic blocks and links them. A program that ends without s_endpgm gets an
/// exit edge; an s_setpc without the getpc/add pattern gets an `Indirect` edge to NoBlock and sets
/// `has_unresolved_indirect` instead of failing. Returns false only for malformed input (a target
/// that is not an instruction boundary, a zero-length instruction, a fork/join).
[[nodiscard]] bool Build(std::span<const Inst> insts, Program& out, BuildError* error = nullptr);

} // namespace GcnV2::Cfg
