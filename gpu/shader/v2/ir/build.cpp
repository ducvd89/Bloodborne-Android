// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/build.h"

#include <utility>

#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/exec_lift.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/dominance.h"
#include "shader/v2/ir/emitter.h"
#include "shader/v2/ir/phi.h"

namespace GcnV2::Ir {

bool BuildIr(std::span<const GcnV2::Inst> insts, const Cfg::Program& cfg,
             const Cfg::Dominators& dominators, const Cfg::Tree& tree, Program& out,
             BuildError* error, const Cfg::ExecLiftInfo* exec_lifts) {
    out = Program{};
    out.machine_instructions = insts.size();
    std::vector<u32> order;
    bool fallback = false;
    CollectBlockOrder(cfg, tree, order, &fallback);
    out.order_fallback = fallback;
    out.block_of_cfg.assign(cfg.blocks.size(), NoBlock);
    for (u32 i = 0; i < order.size(); ++i) {
        const u32 cfg_block = order[i];
        if (cfg_block >= cfg.blocks.size()) {
            if (error != nullptr) {
                error->message = "structured tree names a block outside the CFG";
            }
            return false;
        }
        Block block;
        block.cfg_block = cfg_block;
        block.order = i;
        block.begin_pc = cfg.blocks[cfg_block].begin_pc;
        block.end_pc = cfg.blocks[cfg_block].end_pc;
        block.divergent = cfg.blocks[cfg_block].divergent;
        block.cond = cfg.blocks[cfg_block].cond;
        block.succ = cfg.blocks[cfg_block].succ;
        out.block_of_cfg[cfg_block] = i;
        out.blocks.push_back(std::move(block));
    }

    std::vector<std::vector<u32>> def_blocks;
    CollectDefinitionBlocks(insts, cfg, def_blocks,
                            exec_lifts != nullptr ? exec_lifts->skip_inst : std::span<const u8>{},
                            exec_lifts != nullptr ? exec_lifts->demote_inst : std::span<const u8>{});
    std::vector<std::vector<u32>> frontier;
    ComputeDominanceFrontier(cfg, dominators, frontier);
    InsertPhis(cfg, out, def_blocks, frontier);

    Emitter emitter{insts, cfg, dominators, out, exec_lifts};
    emitter.Run();
    return true;
}

bool BuildFromInstructions(std::span<const GcnV2::Inst> insts, Program& out,
                           BuildError* error) {
    Cfg::Program cfg;
    Cfg::BuildError cfg_error;
    if (!Cfg::Build(insts, cfg, &cfg_error)) {
        if (error != nullptr) {
            error->pc = cfg_error.pc;
            error->message = "CFG: " + cfg_error.message;
        }
        return false;
    }
    Cfg::AnalyzeExec(insts, cfg);
    Cfg::Dominators dominators;
    Cfg::DomError dom_error;
    if (!Cfg::ComputeDominators(cfg, dominators, &dom_error)) {
        if (error != nullptr) {
            error->message = "dominators: " + dom_error.message;
        }
        return false;
    }
    Cfg::LoopInfo loops;
    Cfg::LoopError loop_error;
    if (!Cfg::FindLoops(cfg, dominators, loops, &loop_error)) {
        if (error != nullptr) {
            error->message = "loops: " + loop_error.message;
        }
        return false;
    }
    Cfg::Tree tree;
    Cfg::StructureError structure_error;
    if (!Cfg::Structure(cfg, dominators, loops, tree, &structure_error)) {
        if (error != nullptr) {
            error->message = "structure: " + structure_error.message;
        }
        return false;
    }
    return BuildIr(insts, cfg, dominators, tree, out, error);
}

} // namespace GcnV2::Ir
