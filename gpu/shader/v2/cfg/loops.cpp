// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: loop and reducibility analysis entry point.
#include "shader/v2/cfg/loops.h"

#include <algorithm>

#include "shader/v2/cfg/natural_loops.h"
#include "shader/v2/cfg/scc.h"

namespace GcnV2::Cfg {

bool LoopInfo::Contains(u32 loop, u32 block) const {
    if (loop >= loops.size()) {
        return false;
    }
    const std::vector<u32>& blocks = loops[loop].blocks;
    return std::ranges::binary_search(blocks, block);
}

bool FindLoops(const Program& program, const Dominators& dominators, LoopInfo& out,
               LoopError* error) {
    out = LoopInfo{};
    const u32 n = u32(program.blocks.size());
    out.header_loop.assign(n, NoBlock);
    out.irreducible_block.assign(n, 0);
    if (n == 0) {
        return true;
    }
    MarkIrreducibleSccs(program, dominators, out.irreducible_block, out.irreducible_sccs);
    FindNaturalLoops(program, dominators, out);
    (void)error;
    return true;
}

} // namespace GcnV2::Cfg
