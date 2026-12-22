// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: EXEC mask divergence analysis.
#include "shader/v2/cfg/exec.h"

#include <algorithm>
#include <array>
#include <string_view>

namespace GcnV2::Cfg {

namespace {

bool Is(const Inst& inst, std::string_view name) {
    return std::string_view{inst.name} == name;
}

bool IsCmpx(const Inst& inst) {
    const std::string_view name{inst.name};
    return name.starts_with("V_CMPX") || name.starts_with("V_CMPSX");
}

/// S_AND/OR/XOR/ANDN1/ANDN2/ORN1/ORN2/NAND/NOR/XNOR_SAVEEXEC_B64: all write EXEC implicitly.
bool IsSaveExec(const Inst& inst) {
    return std::string_view{inst.name}.find("SAVEEXEC_B64") != std::string_view::npos;
}

bool IsRestoreOp(const Inst& inst) {
    return Is(inst, "S_MOV_B64") || Is(inst, "S_OR_B64");
}

/// An EXEC write to all ones (the mask of a wave with every lane active).
bool IsAllOnes(const InstOperand& operand) {
    if (operand.field == OperandField::SignedConstIntNeg && operand.code == 193) {
        return true;
    }
    return operand.field == OperandField::LiteralConst && operand.code == 0xFFFFFFFFu;
}

bool WritesExec(const Inst& inst) {
    return IsCmpx(inst) || IsSaveExec(inst) ||
           (inst.dst_count != 0 && inst.dst[0].field == OperandField::ExecLo);
}

bool IsDivergentCondition(BranchCond cond) {
    return cond == BranchCond::Vccz || cond == BranchCond::Vccnz ||
           cond == BranchCond::Execz || cond == BranchCond::Execnz;
}

constexpr u32 RegisterSpace = 256;

} // namespace

void AnalyzeExec(std::span<const Inst> insts, Program& program, ExecInfo* out,
                 std::span<const u8> skip_inst, std::span<const u8> demote_inst) {
    const auto is_ignored = [&](u32 i) {
        return (i < skip_inst.size() && skip_inst[i] != 0) ||
               (i < demote_inst.size() && demote_inst[i] != 0);
    };
    const u32 n = u32(program.blocks.size());
    std::array<u8, RegisterSpace> saved_seen{};
    std::array<u8, RegisterSpace> saved_narrow{};

    // A saveexec register is only meaningful if its save is on a reachable block. The set is
    // still program-wide (not path-sensitive): a restore from a register saved on another path
    // may be accepted as a restore.
    for (u32 b = 0; b < n; ++b) {
        if (!program.IsReachable(b)) {
            continue;
        }
        const Block& block = program.blocks[b];
        for (u32 i = block.begin_index; i <= block.end_index && i < insts.size(); ++i) {
            if (is_ignored(i)) {
                continue;
            }
            const Inst& inst = insts[i];
            if (IsSaveExec(inst) && inst.dst_count != 0 &&
                inst.dst[0].field == OperandField::ScalarGPR &&
                inst.dst[0].code < RegisterSpace) {
                saved_seen[inst.dst[0].code] = 1;
            }
        }
    }

    std::vector<u8> in(n, 0);
    std::vector<u8> out_value(n, 0);
    std::vector<u8> saw_divergent(n, 0);
    for (u32 iteration = 0; iteration <= n + 2; ++iteration) {
        bool changed = false;
        for (u32 b = 0; b < n; ++b) {
            if (!program.IsReachable(b)) {
                continue;
            }
            u8 new_in = 0;
            for (const u32 pred : program.blocks[b].pred) {
                if (pred < n && program.IsReachable(pred) && out_value[pred] != 0) {
                    new_in = 1;
                    break;
                }
            }
            u8 state = new_in;
            bool saw = new_in != 0;
            const Block& block = program.blocks[b];
            for (u32 i = block.begin_index; i <= block.end_index && i < insts.size(); ++i) {
                if (is_ignored(i)) {
                    continue;
                }
                const Inst& inst = insts[i];
                if (!WritesExec(inst)) {
                    continue;
                }
                const bool saveexec = IsSaveExec(inst);
                if (saveexec) {
                    if (inst.dst_count != 0 && inst.dst[0].field == OperandField::ScalarGPR &&
                        inst.dst[0].code < RegisterSpace && state != 0 &&
                        saved_narrow[inst.dst[0].code] == 0) {
                        saved_narrow[inst.dst[0].code] = 1;
                        changed = true;
                    }
                    // Any saveexec may narrow (XOR/NAND/NOR/ANDN2 with -1 certainly do), so
                    // treat all of them as narrowing. This is conservative; an identity
                    // saveexec with -1 only over-marks.
                    state = 1;
                    saw = true;
                } else if (IsCmpx(inst)) {
                    state = 1;
                    saw = true;
                } else if (IsRestoreOp(inst)) {
                    bool has_saved = false;
                    bool maybe_narrow = false;
                    bool full = false;
                    for (u32 source = 0; source < inst.src_count; ++source) {
                        const InstOperand& src = inst.src[source];
                        if (src.field == OperandField::ScalarGPR &&
                            src.code < RegisterSpace && saved_seen[src.code] != 0) {
                            has_saved = true;
                            maybe_narrow |= saved_narrow[src.code] != 0;
                        }
                        full |= IsAllOnes(src);
                    }
                    if (full || (has_saved && !maybe_narrow)) {
                        state = 0;
                    } else {
                        state = 1;
                        saw = true;
                    }
                } else {
                    state = 1;
                    saw = true;
                }
            }
            if (new_in != in[b] || state != out_value[b] || saw != saw_divergent[b]) {
                in[b] = new_in;
                out_value[b] = state;
                saw_divergent[b] = saw ? 1 : 0;
                changed = true;
            }
        }
        if (!changed) {
            break;
        }
    }

    ExecInfo info;
    for (u32 b = 0; b < n; ++b) {
        Block& block = program.blocks[b];
        bool writes = false;
        bool last_restore = false;
        if (program.IsReachable(b)) {
            for (u32 i = block.begin_index; i <= block.end_index && i < insts.size(); ++i) {
                if (is_ignored(i)) {
                    continue;
                }
                const Inst& inst = insts[i];
                if (!WritesExec(inst)) {
                    continue;
                }
                writes = true;
                ++info.exec_writes;
                bool restore = false;
                if (IsSaveExec(inst)) {
                    ++info.saveexec;
                } else if (IsRestoreOp(inst) && !IsCmpx(inst)) {
                    for (u32 source = 0; source < inst.src_count; ++source) {
                        const InstOperand& src = inst.src[source];
                        if ((src.field == OperandField::ScalarGPR && src.code < RegisterSpace &&
                             saved_seen[src.code] != 0) ||
                            IsAllOnes(src)) {
                            restore = true;
                        }
                    }
                    if (restore) {
                        ++info.restores;
                    }
                }
                last_restore = restore;
            }
        }
        block.exec_write = writes;
        block.exec_restore = last_restore;
        block.divergent = program.IsReachable(b) && saw_divergent[b] != 0;
        if (block.divergent) {
            ++info.divergent_blocks;
        }
        for (Edge& edge : block.succ) {
            edge.divergent = block.divergent || IsDivergentCondition(block.cond);
            if (edge.divergent) {
                ++info.divergent_edges;
            }
        }
    }
    if (out != nullptr) {
        *out = info;
    }
}

} // namespace GcnV2::Cfg
