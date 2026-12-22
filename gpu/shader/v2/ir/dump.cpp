// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/dump.h"

#include <algorithm>
#include <cstdio>

namespace GcnV2::Ir {

namespace {

std::string ValueText(const Program& program, u32 id) {
    if (id == NoValue) {
        return "-";
    }
    const ValueInfo& info = program.Value(id);
    std::string text = "v" + std::to_string(id) + ":" + TypeName(info.type);
    if (info.uniform) {
        text += "u";
    }
    if (info.var != NoVar) {
        text += "(" + VariableName(info.var) + ")";
    }
    return text;
}

} // namespace

std::string Dump(const Program& program, u32 max_blocks) {
    std::string out;
    char line[512];
    std::snprintf(line, sizeof(line),
                  "ir: blocks %zu, values %zu, machine instructions %llu, alu %llu+%llu, "
                  "memory %llu, control %llu, other %llu%s\n",
                  program.blocks.size(), program.values.size(),
                  (unsigned long long)program.machine_instructions,
                  (unsigned long long)program.alu_translated,
                  (unsigned long long)program.alu_unsupported,
                  (unsigned long long)program.memory_nodes,
                  (unsigned long long)program.control_ignored,
                  (unsigned long long)program.other_nodes,
                  program.order_fallback ? " (order fallback)" : "");
    out += line;
    const u32 count = max_blocks == 0 ? u32(program.blocks.size())
                                      : std::min<u32>(max_blocks, u32(program.blocks.size()));
    for (u32 b = 0; b < count; ++b) {
        const Block& block = program.blocks[b];
        std::snprintf(line, sizeof(line), "block %u (cfg %u, pc %u..%u%s)\n", b,
                      block.cfg_block, block.begin_pc, block.end_pc,
                      block.divergent ? ", divergent" : "");
        out += line;
        for (const Phi& phi : block.phis) {
            std::snprintf(line, sizeof(line), "  phi %s = %s [", ValueText(program, phi.result).c_str(),
                          VariableName(phi.var).c_str());
            out += line;
            const auto incoming = program.Incoming(phi);
            for (u32 i = 0; i < incoming.size(); ++i) {
                if (incoming[i] == NoValue) {
                    continue;
                }
                std::snprintf(line, sizeof(line), " b%u:%s", i,
                              ValueText(program, incoming[i]).c_str());
                out += line;
            }
            out += " ]\n";
        }
        for (const Inst& inst : block.insts) {
            if (inst.result == NoValue) {
                std::snprintf(line, sizeof(line), "  %s", OpName(inst.op));
                out += line;
            } else {
                std::snprintf(line, sizeof(line), "  %s = %s",
                              ValueText(program, inst.result).c_str(), OpName(inst.op));
                out += line;
            }
            for (const u32 arg : program.Args(inst)) {
                std::snprintf(line, sizeof(line), " %s", ValueText(program, arg).c_str());
                out += line;
            }
            if (inst.op == Op::Const) {
                std::snprintf(line, sizeof(line), " 0x%llx",
                              (unsigned long long)inst.imm);
                out += line;
            }
            if (inst.op == Op::Opaque && inst.imm < program.opaque_names.size()) {
                out += " <" + program.opaque_names[inst.imm] + ">";
            }
            if (IsMemoryOp(inst.op) && inst.imm < program.mem.size()) {
                const MemInfo& mem = program.mem[inst.imm];
                if (mem.name < program.mem_names.size()) {
                    out += " <" + program.mem_names[mem.name] + ">";
                }
                if (mem.kind == MemKind::Export) {
                    std::snprintf(line, sizeof(line), " target=%u en=0x%x%s", mem.exp_target,
                                  mem.exp_en, (mem.flags & MemCompr) != 0 ? " compr" : "");
                    out += line;
                }
            }
            if (inst.pc != 0) {
                std::snprintf(line, sizeof(line), " @%u", inst.pc);
                out += line;
            }
            out += "\n";
        }
    }
    return out;
}

} // namespace GcnV2::Ir
