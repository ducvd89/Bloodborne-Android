// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "shader/v2/ir/program.h"

#include <utility>

namespace GcnV2::Ir {

u32 Program::AddValue(Type type, bool uniform, ValueKind kind, u32 var, u64 entry_bits) {
    ValueInfo info;
    info.type = type;
    info.uniform = uniform;
    info.kind = kind;
    info.var = var;
    info.entry_bits = entry_bits;
    values.push_back(info);
    return u32(values.size() - 1);
}

u32 Program::AddInst(Block& block, Op op, Type type, bool uniform, std::vector<u32> args, u32 imm,
                     u32 flags, u32 pc) {
    Inst inst;
    inst.op = op;
    inst.type = type;
    inst.uniform = uniform;
    inst.flags = flags;
    inst.imm = imm;
    inst.pc = pc;
    inst.args = std::move(args);
    const u32 result = AddValue(type, uniform, ValueKind::Inst);
    inst.result = result;
    Value(result).block = block.order;
    Value(result).index = u32(block.insts.size());
    block.insts.push_back(std::move(inst));
    return result;
}

void Program::AddVoid(Block& block, Op op, std::vector<u32> args, u32 imm, u32 flags, u32 pc) {
    Inst inst;
    inst.op = op;
    inst.type = Type::Undefined;
    inst.flags = flags;
    inst.imm = imm;
    inst.pc = pc;
    inst.args = std::move(args);
    block.insts.push_back(std::move(inst));
}

u32 Program::Undef(Type type, bool uniform) {
    const u64 key = (u64(type) << 1) | u64(uniform);
    const auto it = undef_cache.find(key);
    if (it != undef_cache.end()) {
        return it->second;
    }
    const u32 value = AddValue(type, uniform, ValueKind::Entry);
    undef_cache.emplace(key, value);
    return value;
}

u32 Program::AddOpaque(Block& block, std::string name, Type type, bool uniform,
                       std::vector<u32> args, u32 pc) {
    const u32 name_index = u32(opaque_names.size());
    opaque_names.push_back(std::move(name));
    return AddInst(block, Op::Opaque, type, uniform, std::move(args), name_index, 0, pc);
}

} // namespace GcnV2::Ir
