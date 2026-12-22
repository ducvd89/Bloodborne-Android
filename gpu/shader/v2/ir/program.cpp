// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/program.h"

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>

namespace GcnV2::Ir {

namespace {
constexpr size_t NotInPool = size_t(-1);

/// Offset of a caller's slice that is backed by `pool` itself, or `NotInPool`. Only a slice taken
/// from the same Program (`SetArgs(dst, Args(src))`) can alias it; a range of an unrelated
/// allocation cannot overlap. `std::less` gives the defined strict total order on pointers.
size_t PoolOffset(const std::vector<u32>& pool, const u32* data, size_t count) noexcept {
    if (data == nullptr || count == 0 || pool.empty()) {
        return NotInPool;
    }
    const u32* begin = pool.data();
    const u32* end = begin + pool.size();
    const std::less<const u32*> less;
    if (!less(data, begin) && !less(end, data + count)) {
        return size_t(data - begin);
    }
    return NotInPool;
}
} // namespace

Program::Program(const Program& other)
    : values{other.values}, blocks{other.blocks}, block_of_cfg{other.block_of_cfg},
      opaque_names{other.opaque_names}, unsupported{other.unsupported}, mem{other.mem},
      mem_names{other.mem_names}, undef_cache{other.undef_cache}, arg_pool{other.arg_pool},
      machine_instructions{other.machine_instructions}, alu_translated{other.alu_translated},
      alu_unsupported{other.alu_unsupported}, memory_nodes{other.memory_nodes},
      memory_unsupported{other.memory_unsupported}, control_ignored{other.control_ignored},
      other_nodes{other.other_nodes}, order_fallback{other.order_fallback} {
    RebindArgViews();
}

Program::Program(Program&& other) noexcept
    : values{std::move(other.values)}, blocks{std::move(other.blocks)},
      block_of_cfg{std::move(other.block_of_cfg)}, opaque_names{std::move(other.opaque_names)},
      unsupported{std::move(other.unsupported)}, mem{std::move(other.mem)},
      mem_names{std::move(other.mem_names)}, undef_cache{std::move(other.undef_cache)},
      arg_pool{std::move(other.arg_pool)}, machine_instructions{other.machine_instructions},
      alu_translated{other.alu_translated}, alu_unsupported{other.alu_unsupported},
      memory_nodes{other.memory_nodes}, memory_unsupported{other.memory_unsupported},
      control_ignored{other.control_ignored}, other_nodes{other.other_nodes},
      order_fallback{other.order_fallback} {
    RebindArgViews();
}

Program& Program::operator=(const Program& other) {
    if (this == &other) {
        return *this;
    }
    values = other.values;
    blocks = other.blocks;
    block_of_cfg = other.block_of_cfg;
    opaque_names = other.opaque_names;
    unsupported = other.unsupported;
    mem = other.mem;
    mem_names = other.mem_names;
    undef_cache = other.undef_cache;
    arg_pool = other.arg_pool;
    machine_instructions = other.machine_instructions;
    alu_translated = other.alu_translated;
    alu_unsupported = other.alu_unsupported;
    memory_nodes = other.memory_nodes;
    memory_unsupported = other.memory_unsupported;
    control_ignored = other.control_ignored;
    other_nodes = other.other_nodes;
    order_fallback = other.order_fallback;
    RebindArgViews();
    return *this;
}

Program& Program::operator=(Program&& other) noexcept {
    if (this == &other) {
        return *this;
    }
    values = std::move(other.values);
    blocks = std::move(other.blocks);
    block_of_cfg = std::move(other.block_of_cfg);
    opaque_names = std::move(other.opaque_names);
    unsupported = std::move(other.unsupported);
    mem = std::move(other.mem);
    mem_names = std::move(other.mem_names);
    undef_cache = std::move(other.undef_cache);
    arg_pool = std::move(other.arg_pool);
    machine_instructions = other.machine_instructions;
    alu_translated = other.alu_translated;
    alu_unsupported = other.alu_unsupported;
    memory_nodes = other.memory_nodes;
    memory_unsupported = other.memory_unsupported;
    control_ignored = other.control_ignored;
    other_nodes = other.other_nodes;
    order_fallback = other.order_fallback;
    RebindArgViews();
    return *this;
}

void Program::RebindArgViews() noexcept {
    for (Block& block : blocks) {
        for (Inst& inst : block.insts) {
            inst.args = ArgView{&arg_pool, inst.arg_begin, inst.arg_count};
        }
        for (Phi& phi : block.phis) {
            phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
        }
    }
}

void Program::SetArgs(Inst& inst, ArgList new_args) {
    const u32 count = u32(new_args.size());
    if (count == 0) {
        inst.arg_begin = 0;
        inst.arg_count = 0;
        inst.args = ArgView{&arg_pool, 0, 0};
        return;
    }
    if (count <= inst.arg_count &&
        static_cast<size_t>(inst.arg_begin) + count <= arg_pool.size()) {
        // new_args may be a slice of this pool (SetArgs(dst, Args(src))) and may overlap the
        // destination; std::copy_n is not defined for overlapping ranges.
        std::memmove(arg_pool.data() + inst.arg_begin, new_args.data(),
                     size_t(count) * sizeof(u32));
        inst.arg_count = count;
        inst.args = ArgView{&arg_pool, inst.arg_begin, inst.arg_count};
        return;
    }
    const size_t offset = PoolOffset(arg_pool, new_args.data(), count);
    inst.arg_begin = u32(arg_pool.size());
    inst.arg_count = count;
    if (offset != NotInPool) {
        // Resize first: it may reallocate and invalidate the caller's slice, while the offset
        // stays valid against the new buffer.
        arg_pool.resize(arg_pool.size() + count);
        std::memcpy(arg_pool.data() + inst.arg_begin, arg_pool.data() + offset,
                    size_t(count) * sizeof(u32));
    } else {
        arg_pool.insert(arg_pool.end(), new_args.begin(), new_args.end());
    }
    inst.args = ArgView{&arg_pool, inst.arg_begin, inst.arg_count};
}

void Program::AppendArg(Inst& inst, u32 arg) {
    if (inst.arg_count == 0) {
        inst.arg_begin = u32(arg_pool.size());
        inst.arg_count = 1;
        arg_pool.push_back(arg);
    } else if (static_cast<size_t>(inst.arg_begin) + inst.arg_count == arg_pool.size()) {
        arg_pool.push_back(arg);
        ++inst.arg_count;
    } else {
        const u32 old_begin = inst.arg_begin;
        const u32 old_count = inst.arg_count;
        const u32 new_begin = u32(arg_pool.size());
        arg_pool.resize(arg_pool.size() + old_count + 1);
        std::copy_n(arg_pool.data() + old_begin, old_count, arg_pool.data() + new_begin);
        arg_pool[new_begin + old_count] = arg;
        inst.arg_begin = new_begin;
        inst.arg_count = old_count + 1;
    }
    inst.args = ArgView{&arg_pool, inst.arg_begin, inst.arg_count};
}

void Program::SetIncoming(Phi& phi, ArgList new_incoming) {
    const u32 count = u32(new_incoming.size());
    if (count == 0) {
        phi.arg_begin = 0;
        phi.arg_count = 0;
        phi.incoming = ArgView{&arg_pool, 0, 0};
        return;
    }
    if (count <= phi.arg_count &&
        static_cast<size_t>(phi.arg_begin) + count <= arg_pool.size()) {
        // See SetArgs: the caller's slice can alias this pool and overlap the destination.
        std::memmove(arg_pool.data() + phi.arg_begin, new_incoming.data(),
                     size_t(count) * sizeof(u32));
        phi.arg_count = count;
        phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
        return;
    }
    const size_t offset = PoolOffset(arg_pool, new_incoming.data(), count);
    phi.arg_begin = u32(arg_pool.size());
    phi.arg_count = count;
    if (offset != NotInPool) {
        arg_pool.resize(arg_pool.size() + count);
        std::memcpy(arg_pool.data() + phi.arg_begin, arg_pool.data() + offset,
                    size_t(count) * sizeof(u32));
    } else {
        arg_pool.insert(arg_pool.end(), new_incoming.begin(), new_incoming.end());
    }
    phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
}

void Program::AssignIncoming(Phi& phi, u32 count, u32 fill) {
    if (count == 0) {
        phi.arg_begin = 0;
        phi.arg_count = 0;
        phi.incoming = ArgView{&arg_pool, 0, 0};
        return;
    }
    if (count <= phi.arg_count &&
        static_cast<size_t>(phi.arg_begin) + count <= arg_pool.size()) {
        std::fill_n(arg_pool.data() + phi.arg_begin, count, fill);
        phi.arg_count = count;
        phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
        return;
    }
    phi.arg_begin = u32(arg_pool.size());
    phi.arg_count = count;
    arg_pool.insert(arg_pool.end(), count, fill);
    phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
}

void Program::AppendIncoming(Phi& phi, u32 value) {
    if (phi.arg_count == 0) {
        phi.arg_begin = u32(arg_pool.size());
        phi.arg_count = 1;
        arg_pool.push_back(value);
    } else if (static_cast<size_t>(phi.arg_begin) + phi.arg_count == arg_pool.size()) {
        arg_pool.push_back(value);
        ++phi.arg_count;
    } else {
        const u32 old_begin = phi.arg_begin;
        const u32 old_count = phi.arg_count;
        const u32 new_begin = u32(arg_pool.size());
        arg_pool.resize(arg_pool.size() + old_count + 1);
        std::copy_n(arg_pool.data() + old_begin, old_count, arg_pool.data() + new_begin);
        arg_pool[new_begin + old_count] = value;
        phi.arg_begin = new_begin;
        phi.arg_count = old_count + 1;
    }
    phi.incoming = ArgView{&arg_pool, phi.arg_begin, phi.arg_count};
}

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

u32 Program::AddInst(Block& block, Op op, Type type, bool uniform, ArgList args, u32 imm,
                     u32 flags, u32 pc) {
    Inst inst;
    inst.op = op;
    inst.type = type;
    inst.uniform = uniform;
    inst.flags = flags;
    inst.imm = imm;
    inst.pc = pc;
    SetArgs(inst, args);
    const u32 result = AddValue(type, uniform, ValueKind::Inst);
    inst.result = result;
    Value(result).block = block.order;
    Value(result).index = u32(block.insts.size());
    block.insts.push_back(inst);
    return result;
}

void Program::AddVoid(Block& block, Op op, ArgList args, u32 imm, u32 flags, u32 pc) {
    Inst inst;
    inst.op = op;
    inst.type = Type::Undefined;
    inst.flags = flags;
    inst.imm = imm;
    inst.pc = pc;
    SetArgs(inst, args);
    block.insts.push_back(inst);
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
                       ArgList args, u32 pc) {
    const u32 name_index = u32(opaque_names.size());
    opaque_names.push_back(std::move(name));
    return AddInst(block, Op::Opaque, type, uniform, args, name_index, 0, pc);
}

} // namespace GcnV2::Ir
