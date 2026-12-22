// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: the whole-function state-machine fallback. The structured
// emitter's predecessor relation does not survive the switch (every case is entered from the
// dispatch block), so phi results and every value used outside its defining block are kept in
// Function variables. The switch and the loop around it are the only structured constructs;
// the GCN CFG edges become state transitions.
#include <string>
#include <utility>
#include <vector>

#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

u32 Builder::StateOf(u32 cfg_block) const {
    if (cfg_block == Cfg::NoBlock || cfg_block >= sm_state_of_cfg_.size()) {
        return 0; // leave the program
    }
    return sm_state_of_cfg_[cfg_block];
}

void Builder::CollectStateMachineSpills() {
    sm_spill_.assign(program_.values.size(), 0);
    sm_spill_vars_.assign(program_.values.size(), {});
    sm_phi_vars_.assign(program_.values.size(), {});
    const auto mark = [this](u32 value, u32 use_block) {
        if (value == Ir::NoValue || value >= sm_spill_.size()) {
            return;
        }
        const Ir::ValueInfo& info = program_.Value(value);
        if (info.kind == Ir::ValueKind::Entry) {
            return; // the entry block dominates every case
        }
        if (info.block != use_block) {
            sm_spill_[value] = 1;
        }
    };
    for (const Ir::Block& block : program_.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            for (const u32 arg : program_.Args(inst)) {
                mark(arg, block.order);
            }
        }
        for (const Ir::Phi& phi : block.phis) {
            sm_spill_[phi.result] = 1;
            const auto incoming = program_.Incoming(phi);
            for (u32 pred = 0; pred < incoming.size(); ++pred) {
                if (incoming[pred] == Ir::NoValue) {
                    continue;
                }
                const u32 pred_ir = pred < program_.block_of_cfg.size()
                                        ? program_.block_of_cfg[pred]
                                        : Ir::NoBlock;
                if (pred_ir != Ir::NoBlock) {
                    mark(incoming[pred], pred_ir);
                }
            }
        }
    }
    // The terminator reads SCC/VCC/EXEC through the dominator chain (value_of_var), so their
    // last definitions may be in an earlier block and must be reachable through memory too.
    for (u32 id = 0; id < program_.values.size(); ++id) {
        const Ir::ValueInfo& info = program_.Value(id);
        if (info.kind == Ir::ValueKind::Entry || info.var == Ir::NoVar) {
            continue;
        }
        const Ir::VarRef var = Ir::VariableOf(info.var);
        if (var.kind == Ir::VarKind::Scc || var.kind == Ir::VarKind::Vcc ||
            var.kind == Ir::VarKind::Exec) {
            sm_spill_[id] = 1;
        }
    }
}

void Builder::DeclareStateMachine() {
    CollectStateMachineSpills();
    sm_state_var_ =
        module_.AddLocalVariable(Ptr(spv::StorageClass::Function, T(Basic::U32)),
                                 spv::StorageClass::Function);
    module_.Name(sm_state_var_, "sm_state");
    for (u32 id = 0; id < program_.values.size(); ++id) {
        if (sm_spill_[id] == 0) {
            continue;
        }
        const Sirit::Id type = TypeOf(program_.Value(id).type);
        const Sirit::Id var = module_.AddLocalVariable(
            Ptr(spv::StorageClass::Function, type), spv::StorageClass::Function);
        module_.Name(var, "sm_value_" + std::to_string(id));
        sm_spill_vars_[id] = var;
        if (program_.Value(id).kind == Ir::ValueKind::Phi) {
            sm_phi_vars_[id] = var;
        }
    }
}

void Builder::EmitStateMachinePhis(const Ir::Block& block) {
    for (const Ir::Phi& phi : block.phis) {
        const Sirit::Id type = TypeOf(phi.type);
        const Sirit::Id var = sm_phi_vars_[phi.result];
        if (var.value == 0) {
            Fail("state_machine", "phi without a Function variable");
            return;
        }
        SetValue(phi.result, module_.OpLoad(type, var), type);
    }
}

void Builder::EmitStateMachineTerminator(const Ir::Block& block) {
    phase_ = "state_machine_terminator";
    const u32 cfg_block = block.cfg_block;
    const Cfg::Block& cfg = cfg_.blocks[cfg_block];
    if (cfg.succ.size() > 2) {
        Fail("successors", std::to_string(cfg_block));
        return;
    }
    Sirit::Id condition{};
    if (cfg.succ.size() == 2) {
        condition = BranchCondition(block);
        if (failed_) {
            return;
        }
    }
    // Store every successor's phi input on this edge. The variable of the successor that is not
    // taken is overwritten by the edge that actually enters it, so no selection is needed here.
    for (const Cfg::Edge& edge : cfg.succ) {
        const u32 target = edge.target;
        if (target == Cfg::NoBlock || target >= cfg_.blocks.size()) {
            continue;
        }
        const u32 target_ir = program_.block_of_cfg[target];
        if (target_ir == Ir::NoBlock) {
            continue;
        }
        for (const Ir::Phi& phi : program_.blocks[target_ir].phis) {
            const auto phi_in = program_.Incoming(phi);
            const u32 incoming =
                cfg_block < phi_in.size() ? phi_in[cfg_block] : Ir::NoValue;
            const Sirit::Id type = TypeOf(phi.type);
            const Sirit::Id value =
                incoming != Ir::NoValue ? As(Value(incoming), type) : Undef(type);
            module_.OpStore(sm_phi_vars_[phi.result], value);
        }
    }
    if (cfg.succ.size() == 1) {
        module_.OpStore(sm_state_var_, ConstU32(StateOf(cfg.succ[0].target)));
    } else if (cfg.succ.size() == 2) {
        const Sirit::Id taken = ConstU32(StateOf(cfg.succ[0].target));
        const Sirit::Id fallthrough = ConstU32(StateOf(cfg.succ[1].target));
        module_.OpStore(sm_state_var_,
                        module_.OpSelect(T(Basic::U32), condition, taken, fallthrough));
    } else {
        module_.OpStore(sm_state_var_, ConstU32(0));
    }
    module_.OpBranch(sm_join_);
}

Sirit::Id Builder::BranchCondition(const Ir::Block& block) {
    const u32 cfg_block = block.cfg_block;
    const auto value_of_var = [&](Ir::VarKind kind, Ir::Type type) -> Sirit::Id {
        const u32 var = Ir::VariableId(kind, 0);
        for (auto it = block.insts.rbegin(); it != block.insts.rend(); ++it) {
            if (it->result != Ir::NoValue && program_.Value(it->result).var == var) {
                return Value(it->result);
            }
        }
        for (const Ir::Phi& phi : block.phis) {
            if (phi.var == var) {
                return Value(phi.result);
            }
        }
        // The reaching definition of SCC/VCC/EXEC is the last definition in the nearest
        // dominator. Scan the IR block that corresponds to each dominator, not the machine
        // instruction range: the machine index range says nothing about the IR value list.
        u32 cfg_it = dominators_.idom[cfg_block];
        for (u32 guard = 0; guard <= cfg_.blocks.size(); ++guard) {
            if (cfg_it == Cfg::NoBlock || cfg_it >= cfg_.blocks.size()) {
                break;
            }
            const u32 ir_block = cfg_it < ir_of_cfg_.size() ? ir_of_cfg_[cfg_it] : Ir::NoBlock;
            if (ir_block != Ir::NoBlock && ir_block < program_.blocks.size()) {
                const Ir::Block& dominator = program_.blocks[ir_block];
                for (auto it = dominator.insts.rbegin(); it != dominator.insts.rend(); ++it) {
                    if (it->result != Ir::NoValue && program_.Value(it->result).var == var) {
                        return Value(it->result);
                    }
                }
                for (const Ir::Phi& phi : dominator.phis) {
                    if (phi.var == var) {
                        return Value(phi.result);
                    }
                }
            }
            if (cfg_it == cfg_.entry) {
                return EntryValueOfVar(var, type);
            }
            const u32 next = dominators_.idom[cfg_it];
            if (next == cfg_it) {
                break;
            }
            cfg_it = next;
        }
        return EntryValueOfVar(var, type);
    };
    switch (block.cond) {
    case Cfg::BranchCond::Scc0:
        return module_.OpLogicalNot(T(Basic::Bool),
                                    value_of_var(Ir::VarKind::Scc, Ir::Type::U1));
    case Cfg::BranchCond::Scc1:
        return value_of_var(Ir::VarKind::Scc, Ir::Type::U1);
    case Cfg::BranchCond::Vccz:
    case Cfg::BranchCond::Execz: {
        const Sirit::Id v = value_of_var(block.cond == Cfg::BranchCond::Vccz
                                             ? Ir::VarKind::Vcc
                                             : Ir::VarKind::Exec,
                                         Ir::Type::B64);
        const auto mask = stage_ != Stage::Compute && subgroup_size_ == 32
                              ? module_.OpBitwiseAnd(T(Basic::U64), AsU64(v), live_mask_) : AsU64(v);
        return module_.OpIEqual(T(Basic::Bool), mask, ConstU64(0));
    }
    case Cfg::BranchCond::Vccnz:
    case Cfg::BranchCond::Execnz: {
        const Sirit::Id v = value_of_var(block.cond == Cfg::BranchCond::Vccnz
                                             ? Ir::VarKind::Vcc
                                             : Ir::VarKind::Exec,
                                         Ir::Type::B64);
        const auto mask = stage_ != Stage::Compute && subgroup_size_ == 32
                              ? module_.OpBitwiseAnd(T(Basic::U64), AsU64(v), live_mask_) : AsU64(v);
        return module_.OpINotEqual(T(Basic::Bool), mask, ConstU64(0));
    }
    case Cfg::BranchCond::LaneTrue:
        return block.branch_cond != Ir::NoValue ? As(Value(block.branch_cond), T(Basic::Bool))
                                                : ConstBool(true);
    case Cfg::BranchCond::LaneFalse:
        return block.branch_cond != Ir::NoValue
                   ? module_.OpLogicalNot(T(Basic::Bool),
                                          As(Value(block.branch_cond), T(Basic::Bool)))
                   : ConstBool(false);
    case Cfg::BranchCond::Indirect:
        Fail("indirect_branch", "block " + std::to_string(cfg_block));
        return {};
    case Cfg::BranchCond::None:
    case Cfg::BranchCond::End:
        return ConstBool(true);
    }
    return ConstBool(true);
}

} // namespace GcnV2::Spirv
