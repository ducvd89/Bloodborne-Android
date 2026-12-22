// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/phi.h"

#include <algorithm>

namespace GcnV2::Ir {

u32 InsertPhis(const Cfg::Program& cfg, Program& program,
               const std::vector<std::vector<u32>>& def_blocks,
               const std::vector<std::vector<u32>>& frontier) {
    const size_t block_count = cfg.blocks.size();
    std::vector<std::vector<u8>> has_phi(block_count, std::vector<u8>(VarCount, 0));
    u32 count = 0;
    for (u32 var = 0; var < VarCount; ++var) {
        if (def_blocks[var].empty()) {
            continue;
        }
        std::vector<u32> work = def_blocks[var];
        std::vector<u8> queued(block_count, 0);
        for (const u32 b : work) {
            if (b < block_count) {
                queued[b] = 1;
            }
        }
        while (!work.empty()) {
            const u32 b = work.back();
            work.pop_back();
            if (b >= frontier.size()) {
                continue;
            }
            for (const u32 d : frontier[b]) {
                if (d >= block_count || program.block_of_cfg[d] == NoBlock ||
                    has_phi[d][var] != 0) {
                    continue;
                }
                has_phi[d][var] = 1;
                Block& block = program.blocks[program.block_of_cfg[d]];
                Phi phi;
                phi.var = var;
                phi.type = VariableType(var);
                phi.uniform = VariableUniform(var);
                phi.result = program.AddValue(phi.type, phi.uniform, ValueKind::Phi, var);
                program.Value(phi.result).block = block.order;
                program.Value(phi.result).index = u32(block.phis.size());
                program.AssignIncoming(phi, u32(block_count), NoValue);
                block.phis.push_back(phi);
                ++count;
                const bool is_def =
                    std::find(def_blocks[var].begin(), def_blocks[var].end(), d) !=
                    def_blocks[var].end();
                if (!is_def && queued[d] == 0) {
                    queued[d] = 1;
                    work.push_back(d);
                }
            }
        }
    }
    return count;
}

} // namespace GcnV2::Ir
