// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: natural loops (dominance back edges) and irreducible SCCs. A loop is
// simple when every edge leaving it goes to the same merge block; the structurer needs that for
// a single SPIR-V loop merge. Anything else takes the explicit state-machine fallback.
#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"

namespace GcnV2::Cfg {

struct Loop {
    u32 header = NoBlock;
    std::vector<u32> blocks; ///< sorted, header included
    u32 merge = NoBlock;     ///< common exit target, or Program::exit
    bool simple = false;
    bool divergent = false;
};

struct LoopInfo {
    std::vector<Loop> loops;
    std::vector<u32> header_loop;      ///< block -> index in `loops`, or NoBlock
    std::vector<u8> irreducible_block; ///< block belongs to an SCC with several entries
    u32 irreducible_sccs = 0;
    u32 back_edges = 0;

    [[nodiscard]] bool IsHeader(u32 block) const {
        return block < header_loop.size() && header_loop[block] != NoBlock;
    }
    [[nodiscard]] bool Contains(u32 loop, u32 block) const;
};

struct LoopError {
    std::string message;
};

/// Fills natural loops and marks irreducible SCCs. Loops that are not simple are still listed
/// (the structurer then falls back to a state machine for the whole program).
[[nodiscard]] bool FindLoops(const Program& program, const Dominators& dominators, LoopInfo& out,
                             LoopError* error = nullptr);

} // namespace GcnV2::Cfg
