// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: typed memory, EXP and VINTRP. Buffers are storage buffers at
// their plan slot; the V# base is the binding base, so the shader address is the GCN in-buffer
// offset (element offset, voffset, soffset and index*stride). Images use a separate sampled image
// and sampler variable per plan slot, as the plan keeps them separate.
#include <algorithm>
#include <array>
#include <bit>
#include <string_view>

#include "games/game_profile.h"
#include "shader/abi_v2/bindings.h"
#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/spirv/spirv_builder.h"
#include "shader/abi_v2/spec_constants.h"

namespace GcnV2::Spirv {

namespace {

/// Constant bits behind an IR value: a bare Const or a copy/bitcast of one. The plan tracer has
/// the same fold, but it is private to the planner; the image offset needs it in the emitter to
/// choose ConstOffset (the only offset form SPIR-V allows outside gathers). With
/// `patch_base_zero` the local stage's initial VGPR1 also folds to zero: the driver runs the
/// local shader once per patch with the patch-relative base in V1, and the old frontend writes
/// V1 = 0 in the prologue (frontend/translate/translate.cpp:202). Other entry values stay
/// unknown; a base built from a vertex attribute is not the patch slot.
bool ConstantBits(const Ir::Program& program, u32 value, u32& bits, u32 depth = 0,
                  bool patch_base_zero = false) {
    if (depth > 16 || value == Ir::NoValue || value >= program.values.size()) {
        return false;
    }
    const Ir::ValueInfo& info = program.Value(value);
    if (info.kind == Ir::ValueKind::Entry) {
        if (!patch_base_zero || info.type != Ir::Type::B32 || info.var == Ir::NoVar) {
            return false;
        }
        const Ir::VarRef var = Ir::VariableOf(info.var);
        if (var.kind != Ir::VarKind::Vgpr || var.index != 1) {
            return false;
        }
        bits = 0;
        return true;
    }
    if (info.kind != Ir::ValueKind::Inst || info.block == Ir::NoBlock) {
        return false;
    }
    const Ir::Inst& inst = program.blocks[info.block].insts[info.index];
    if (inst.op == Ir::Op::Const) {
        bits = inst.imm;
        return true;
    }
    const auto args = program.Args(inst);
    if (inst.op == Ir::Op::IAdd || inst.op == Ir::Op::ISub || inst.op == Ir::Op::IMul ||
        inst.op == Ir::Op::And || inst.op == Ir::Op::Or || inst.op == Ir::Op::Shl) {
        // The IR keeps the machine instruction's arithmetic: shift counts like `7 & 0x1f` and
        // the masks a program computes are ordinary And/Or/Shl nodes, not literals, and a patch
        // slot is reached with IMul/IAdd. Folding them here is exact; without it a local
        // stage's address looks dynamic and the patch offset cannot be recovered.
        if (args.size() < 2) {
            return false;
        }
        u32 left = 0;
        u32 right = 0;
        if (!ConstantBits(program, args[0], left, depth + 1, patch_base_zero) ||
            !ConstantBits(program, args[1], right, depth + 1, patch_base_zero)) {
            return false;
        }
        if (inst.op == Ir::Op::And) {
            bits = left & right;
        } else if (inst.op == Ir::Op::Or) {
            bits = left | right;
        } else if (inst.op == Ir::Op::IAdd) {
            bits = left + right;
        } else if (inst.op == Ir::Op::ISub) {
            bits = left - right;
        } else if (inst.op == Ir::Op::IMul) {
            bits = left * right;
        } else {
            bits = right >= 32 ? 0 : left << right;
        }
        return true;
    }
    if ((inst.op != Ir::Op::Copy && inst.op != Ir::Op::Bitcast) || args.empty()) {
        return false;
    }
    return ConstantBits(program, args[0], bits, depth + 1, patch_base_zero);
}

} // namespace


std::vector<u32> Builder::MemResults(u32 mem_index) {
    const u32 group =
        mem_index < program_.mem.size() ? program_.mem[mem_index].group : mem_index;
    if (const auto it = mem_results_.find(group); it != mem_results_.end()) {
        return it->second;
    }
    const Ir::MemInfo& mem = program_.mem[group];
    std::vector<u32> results(mem.words, Ir::NoValue);
    for (const Ir::Block& block : program_.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= program_.mem.size() ||
                inst.result == Ir::NoValue) {
                continue;
            }
            const Ir::MemInfo& node = program_.mem[inst.imm];
            if (node.group != group) {
                continue;
            }
            if (node.word < results.size()) {
                results[node.word] = inst.result;
            }
        }
    }
    mem_results_.emplace(group, results);
    return results;
}

Sirit::Id Builder::BufferStride(u32 slot) {
    if (slot >= plan_.resources.size()) {
        Fail("buffer_stride", "no resource for an indexed buffer");
        return ConstU32(0);
    }
    const Plan::Resource& resource = plan_.resources[slot];
    if (resource.source_count < 2) {
        Fail("buffer_stride", "resource " + std::to_string(slot) + " has no V# word 1");
        return ConstU32(0);
    }
    const Plan::DwordSource& source = resource.sources[1];
    Sirit::Id dword{};
    if (source.kind == Plan::RefKind::Immediate) {
        dword = ConstU32(u32(source.value));
    } else if (source.kind == Plan::RefKind::UserData && source.modified == 0) {
        const u32 index = source.offset / 4;
        const u32 slot_index = source.table ? index : source.root + index;
        if (source.table) {
            const Sirit::Id pointer = module_.OpAccessChain(
                Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), ConstantVar(source.root),
                ConstU32(0), ConstU32(slot_index));
            dword = module_.OpLoad(T(Basic::U32), pointer);
        } else {
            dword = UserDataWord(slot_index);
        }
    } else {
        Fail("buffer_stride", "resource " + std::to_string(slot) + " has a dynamic V# stride");
        return ConstU32(0);
    }
    // V# word 1 holds the stride in bits 16-29; bits 30-31 are the cache and swizzle enables.
    return module_.OpBitFieldUExtract(T(Basic::U32), dword, ConstU32(16), ConstU32(14));
}

Sirit::Id Builder::BufferAddress(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    Sirit::Id address = ConstU32(mem.offset);
    const auto args = program_.Args(inst);
    const auto add = [&](Sirit::Id value) { address = AddU32(address, AsU32(value)); };
    if (mem.soffset_arg != Ir::NoArg) {
        add(Value(args[mem.soffset_arg]));
    }
    if ((mem.flags & Ir::MemOffen) != 0 && mem.address_arg != Ir::NoArg) {
        add(Value(args[mem.address_arg]));
    }
    if ((mem.flags & Ir::MemAddr64) != 0 && mem.address_arg != Ir::NoArg) {
        add(module_.OpUConvert(T(Basic::U32), AsU64(Value(args[mem.address_arg]))));
    }
    if ((mem.flags & Ir::MemIdxen) != 0 && mem.index_arg != Ir::NoArg) {
        const Sirit::Id index = AsU32(Value(args[mem.index_arg]));
        const u32 slot = plan_.node_slots[inst.imm];
        const Sirit::Id stride = ready_ != nullptr
            ? module_.OpBitFieldUExtract(T(Basic::U32),
                AsU32(Value(args[mem.resource_arg + 1])), ConstU32(16), ConstU32(14))
            : BufferStride(slot);
        add(MulU32(index, stride));
    }
    if (mem.offset_arg != Ir::NoArg) {
        add(Value(args[mem.offset_arg]));
    }
    if (const Sirit::Id offset = NodeBufferOffset(inst); offset.value != 0) {
        add(offset);
    }
    return address;
}

Sirit::Id Builder::LoadTableWord(u32 slot, Sirit::Id byte_address) {
    const u32 index = TableBufferIndex(slot);
    if (index >= ::Shader::AbiV2::TableBuffers) {
        return ConstU32(0u);
    }
    const u32 entry = ::Shader::AbiV2::TableEntryDword(index);
    const Sirit::Id u32_type = T(Basic::U32);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id address = TableLoadU64(entry);
    const Sirit::Id size = TableWord(entry + 2u);
    const Sirit::Id offset = module_.OpUConvert(u64_type, AsU32(byte_address));
    const Sirit::Id end = module_.OpIAdd(u64_type, offset, ConstU64(4u));
    const Sirit::Id in_range =
        module_.OpULessThanEqual(T(Basic::Bool), end, module_.OpUConvert(u64_type, size));
    // Clamp an out-of-range offset to the last dword of the range and select the result to zero:
    // a speculative read past the V# range is what faulted the GPU on the vertex-stream path.
    const Sirit::Id last =
        module_.OpSelect(u64_type, module_.OpUGreaterThanEqual(T(Basic::Bool), size, ConstU32(4u)),
                         module_.OpISub(u64_type, module_.OpUConvert(u64_type, size),
                                        ConstU64(4u)),
                         ConstU64(0u));
    const Sirit::Id clamped = module_.OpSelect(
        u64_type, module_.OpULessThanEqual(T(Basic::Bool), offset, last), offset, last);
    const Sirit::Id element = module_.OpConvertUToPtr(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, u32_type),
        module_.OpIAdd(u64_type, address, clamped));
    const Sirit::Id loaded = NoteType(
        module_.OpLoad(u32_type, element, spv::MemoryAccessMask::Aligned, 4u), u32_type);
    return NoteType(module_.OpSelect(u32_type, in_range, loaded, ConstU32(0u)), u32_type);
}

Sirit::Id Builder::LoadTableSubDword(u32 slot, Sirit::Id byte_address, u32 bytes) {
    const u32 index = TableBufferIndex(slot);
    if (index >= ::Shader::AbiV2::TableBuffers) {
        return ConstU32(0u);
    }
    const u32 entry = ::Shader::AbiV2::TableEntryDword(index);
    const Sirit::Id u32_type = T(Basic::U32);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id elem_type = T(bytes == 1 ? Basic::U8 : Basic::U16);
    module_.AddCapability(bytes == 1 ? spv::Capability::StorageBuffer8BitAccess
                                     : spv::Capability::StorageBuffer16BitAccess);
    module_.AddExtension(bytes == 1 ? "SPV_KHR_8bit_storage" : "SPV_KHR_16bit_storage");
    const Sirit::Id address = TableLoadU64(entry);
    const Sirit::Id size = TableWord(entry + 2u);
    const Sirit::Id offset = module_.OpUConvert(u64_type, AsU32(byte_address));
    const Sirit::Id end = module_.OpIAdd(u64_type, offset, ConstU64(bytes));
    const Sirit::Id in_range =
        module_.OpULessThanEqual(T(Basic::Bool), end, module_.OpUConvert(u64_type, size));
    const Sirit::Id last =
        module_.OpSelect(u64_type,
                         module_.OpUGreaterThanEqual(T(Basic::Bool), size, ConstU32(bytes)),
                         module_.OpISub(u64_type, module_.OpUConvert(u64_type, size),
                                        ConstU64(bytes)),
                         ConstU64(0u));
    const Sirit::Id clamped = module_.OpSelect(
        u64_type, module_.OpULessThanEqual(T(Basic::Bool), offset, last), offset, last);
    const Sirit::Id element = module_.OpConvertUToPtr(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, elem_type),
        module_.OpIAdd(u64_type, address, clamped));
    const Sirit::Id raw_elem = NoteType(
        module_.OpLoad(elem_type, element, spv::MemoryAccessMask::Aligned, bytes), elem_type);
    const Sirit::Id loaded = NoteType(module_.OpUConvert(u32_type, raw_elem), u32_type);
    return NoteType(module_.OpSelect(u32_type, in_range, loaded, ConstU32(0u)), u32_type);
}

Sirit::Id Builder::TableRangePointer(u32 slot, Sirit::Id byte_address, u32 bytes,
                                     Sirit::Id elem_type, Sirit::Id& in_range,
                                     bool require_dword_aligned) {
    const u32 index = TableBufferIndex(slot);
    if (index >= ::Shader::AbiV2::TableBuffers) {
        Fail("table_bounds", "buffer slot past table capacity");
        in_range = ConstBool(false);
        return {};
    }
    const u32 entry = ::Shader::AbiV2::TableEntryDword(index);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id address = TableLoadU64(entry);
    const Sirit::Id size = TableWord(entry + 2u);
    const Sirit::Id offset = module_.OpUConvert(u64_type, AsU32(byte_address));
    const Sirit::Id end = module_.OpIAdd(u64_type, offset, ConstU64(bytes));
    in_range =
        module_.OpULessThanEqual(T(Basic::Bool), end, module_.OpUConvert(u64_type, size));
    if (require_dword_aligned) {
        const Sirit::Id aligned_off = module_.OpIEqual(
            T(Basic::Bool), module_.OpBitwiseAnd(u64_type, offset, ConstU64(3u)),
            ConstU64(0u));
        in_range = module_.OpLogicalAnd(T(Basic::Bool), in_range, aligned_off);
    }
    return module_.OpConvertUToPtr(Ptr(spv::StorageClass::PhysicalStorageBuffer, elem_type),
                                   module_.OpIAdd(u64_type, address, offset));
}

Sirit::Id Builder::FlatWord(u32 index) {
    uses_flat_ud_ = true;
    // The row's flat entry of this stage: {address, size} of the flattened user-data record,
    // bounds-checked exactly like a V# entry so a speculative load never leaves the range.
    const u32 entry = ::Shader::AbiV2::TableEntryDword(
        ::Shader::AbiV2::TableFlatEntry(stage_ == Stage::Vertex));
    const Sirit::Id u32_type = T(Basic::U32);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id address = TableLoadU64(entry);
    const Sirit::Id size = TableWord(entry + 2u);
    const Sirit::Id offset = ConstU64(u64(index) * sizeof(u32));
    const Sirit::Id end = module_.OpIAdd(u64_type, offset, ConstU64(4u));
    const Sirit::Id in_range =
        module_.OpULessThanEqual(T(Basic::Bool), end, module_.OpUConvert(u64_type, size));
    const Sirit::Id last =
        module_.OpSelect(u64_type, module_.OpUGreaterThanEqual(T(Basic::Bool), size, ConstU32(4u)),
                         module_.OpISub(u64_type, module_.OpUConvert(u64_type, size),
                                        ConstU64(4u)),
                         ConstU64(0u));
    const Sirit::Id clamped = module_.OpSelect(
        u64_type, module_.OpULessThanEqual(T(Basic::Bool), offset, last), offset, last);
    const Sirit::Id element = module_.OpConvertUToPtr(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, u32_type),
        module_.OpIAdd(u64_type, address, clamped));
    const Sirit::Id loaded = NoteType(
        module_.OpLoad(u32_type, element, spv::MemoryAccessMask::Aligned, 4u), u32_type);
    return NoteType(module_.OpSelect(u32_type, in_range, loaded, ConstU32(0u)), u32_type);
}

Sirit::Id Builder::NodeBufferOffset(const Ir::Inst& inst) {
    // A read V# is bound at the storage alignment below its guest base address; the binder puts
    // the remaining bytes in PushData::buf_offsets, as the old backend's DefineBufferProperties
    // reads them. Only a plan Buffer is bound that way: the constant table and the fallback
    // buffers are bound at their own start and carry no offset.
    if (!buffer_offsets_) {
        return {};
    }
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot != Plan::NoSlot && slot < plan_.resources.size() &&
        plan_.resources[slot].kind == Plan::ResourceKind::Buffer) {
        // The table entry carries the exact (unaligned) start address, so the sub-alignment
        // offset is already in it.
        return table_ || ready_ != nullptr ? Sirit::Id{} : BufferOffset(slot);
    }
    return {};
}

Sirit::Id Builder::LoadWord(const Ir::Inst& inst, const Ir::MemInfo& mem,
                            Sirit::Id byte_address) {
    if (ready_ != nullptr) {
        return ReadyLoad(inst, mem, byte_address);
    }
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot != Plan::NoSlot) {
        if (PagedSlot(slot)) {
            // BB_LAYER_MEMORY: the binding is the slot's record, not a V# range.
            return PagedLoadWord(inst, slot, byte_address);
        }
        if (table_ && slot < plan_.resources.size() &&
            plan_.resources[slot].kind == Plan::ResourceKind::Buffer) {
            return LoadTableWord(slot, byte_address);
        }
    }
    Sirit::Id buffer{};
    if (!PlainWordBuffer(inst, mem, buffer)) {
        return {};
    }
    return LoadWordAt(buffer, WordIndex(byte_address));
}

Sirit::Id Builder::WordIndex(Sirit::Id byte_address) {
    // A translation-time address (the instruction's immediate offset, a constant soffset, the
    // binding's fixed remainder) is a constant index, as the old backend's: an expression the
    // driver only later folds leaves every chain looking dynamic and blocks vector loads.
    const Sirit::Id word_address = AsU32(byte_address);
    u32 address_bits = 0;
    if (WordConstant(word_address, address_bits) && address_bits % 4 == 0) {
        return ConstU32(address_bits / 4);
    }
    return module_.OpShiftRightLogical(T(Basic::U32), word_address, ConstU32(2));
}

bool Builder::PlainWordBuffer(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id& buffer) {
    buffer = {};
    if (ready_ != nullptr) {
        return false; // the Ready reader has its own wide path
    }
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot != Plan::NoSlot) {
        if (PagedSlot(slot) || UsesTableBuffer(slot)) {
            return false; // both bounds-check and translate one word at a time
        }
        buffer = BufferVar(slot);
        return buffer.value != 0;
    }
    if (mem.kind == Ir::MemKind::ScalarLoad && mem.resource_arg == Ir::NoArg) {
        // An untraced constant table still has a user-data pointer; the temporary ABI binds it
        // at 16384 + root so a runtime table offset can be read. Not a plan slot.
        const auto args = program_.Args(inst);
        const u32 address =
            mem.address_arg != Ir::NoArg && mem.address_arg < args.size()
                ? args[mem.address_arg]
                : Ir::NoValue;
        buffer = ConstantVar(ConstantRoot(address));
        return buffer.value != 0;
    }
    buffer = BufferForMem(inst, mem);
    return buffer.value != 0;
}

Sirit::Id Builder::LoadWordAt(Sirit::Id buffer, Sirit::Id index) {
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);
    return NoteType(module_.OpLoad(T(Basic::U32), pointer), T(Basic::U32));
}

bool Builder::EmitScalarLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    Sirit::Id address = ConstU32(mem.offset);
    if (mem.offset_arg != Ir::NoArg) {
        address = AddU32(address, AsU32(Value(program_.Args(inst)[mem.offset_arg])));
    }
    // An S_LOAD through a traced read V# reads the same descriptor as a vector load, so it needs
    // the same sub-alignment bytes; the constant-table fallback binds at its own start (zero).
    if (const Sirit::Id offset = NodeBufferOffset(inst); offset.value != 0) {
        address = AddU32(address, offset);
    }
    const std::vector<u32> results = MemResults(inst.imm);
    // BB_V2_READY_SRT_DIRECT: a run of SRT words goes through one 16-byte load per chunk. The
    // reader returns the raw words; the SRT path has no V# range check to apply per word.
    if (ready_ != nullptr && ready_->srt_direct && ready_->ReadsRealData() && mem.words >= 2) {
        const auto wide = ReadySrtWords(inst, mem, address, mem.words, ready_->uniform_reads);
        if (wide[0].value != 0) {
            for (u32 word = 0; word < mem.words; ++word) {
                if (word < results.size() && results[word] != Ir::NoValue) {
                    SetValue(results[word], wide[word], T(Basic::U32));
                }
            }
            return true;
        }
    }
    // BB_V2_READY_FLAT_ROOTS: an S_BUFFER run through a CPU-resolved V# reads its words behind
    // one guard and one wide load per chunk, instead of one range check, one page-walk branch
    // and one scalar load per word. An untraced V# or a run the CPU did not resolve keeps the
    // per-word path below.
    if (ready_ != nullptr && ready_->flat_roots && ready_->ReadsRealData() && mem.words >= 2 &&
        mem.words <= 16 && mem.resource_arg != Ir::NoArg) {
        const auto wide = ReadyFlatBufferWords(inst, mem, address, mem.words,
                                               mem.kind == Ir::MemKind::ScalarLoad);
        if (wide[0].value != 0) {
            for (u32 word = 0; word < mem.words; ++word) {
                if (word < results.size() && results[word] != Ir::NoValue) {
                    SetValue(results[word], wide[word], T(Basic::U32));
                }
            }
            return true;
        }
    }
    if (Game::V2AccessWords() && mem.words >= 2) {
        // One dword index for the whole run: the words stay adjacent, so the driver widens
        // them into one wide load (BB_V2_ACCESS_WORDS).
        Sirit::Id buffer{};
        if (PlainWordBuffer(inst, mem, buffer)) {
            const Sirit::Id base = WordIndex(address);
            for (u32 word = 0; word < mem.words; ++word) {
                const Sirit::Id value = LoadWordAt(buffer, AddU32(base, ConstU32(word)));
                if (word < results.size() && results[word] != Ir::NoValue) {
                    SetValue(results[word], value, T(Basic::U32));
                }
            }
            return true;
        }
    }
    for (u32 word = 0; word < mem.words; ++word) {
        const Sirit::Id offset = word == 0 ? address : module_.OpIAdd(
                                                         T(Basic::U32), address,
                                                         ConstU32(word * 4));
        const Sirit::Id value = LoadWord(inst, mem, offset);
        if (value.value == 0) {
            return Fail("dynamic_resource", "scalar load without a buffer");
        }
        if (word < results.size() && results[word] != Ir::NoValue) {
            SetValue(results[word], value, T(Basic::U32));
        }
    }
    return true;
}

bool Builder::EmitBufferLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // BB_LAYER_MEMORY: the paged path reads one dword at a time through the page table. A
    // formatted or sub-dword access has no lowering there (the old backend's typed paged reads
    // are a different path); refuse so the dispatch stays on the old pipeline.
    // A formatted read loads its words through LoadWord, which reads a paged slot through the
    // page table, and converts them like any other formatted read.
    if (const u32 slot = MemSlot(inst); slot != Plan::NoSlot && PagedSlot(slot)) {
        if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) == 0 &&
            (mem.size == 1 || mem.size == 2)) {
            return Fail("paged_subdword", std::to_string(mem.size));
        }
    }
    // A formatted access is still a typed read of the buffer the V# names; the ES/GS ring
    // lowerings match the untyped BufferLoad/Store the old frontend's RingAccessElimination
    // also matches, so the format wins when both flags are present.
    if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
        // BB_V2_READY_FORMATTED: a BUFFER_LOAD_FORMAT_* read has no translation-time format;
        // the descriptor's own dfmt/nfmt/DST_SEL are decoded at run time.
        if (ready_ != nullptr && ready_->allow_formatted && (mem.flags & Ir::MemTyped) == 0) {
            return EmitReadyFormattedLoad(inst, mem);
        }
        Plan::BufferFormat format;
        std::string detail;
        if (!FormatOfMem(inst, mem, format, detail)) {
            return Fail("buffer_form", detail);
        }
        return EmitFormattedBufferLoad(inst, mem, format);
    }
    if (stage_ == Stage::Geometry &&
        (mem.flags & (Ir::MemGlc | Ir::MemSlc)) == (Ir::MemGlc | Ir::MemSlc)) {
        return EmitGeometryLoad(inst, mem);
    }
    const Sirit::Id address = BufferAddress(inst, mem);
    const std::vector<u32> results = MemResults(inst.imm);
    if (mem.size == 1 || mem.size == 2) {
        const u32 bits = u32(mem.size) * 8;
        Sirit::Id value{};
        if (const u32 slot = MemSlot(inst); UsesTableBuffer(slot)) {
            const Sirit::Id raw = LoadTableSubDword(slot, address, mem.size);
            if ((mem.flags & Ir::MemSigned) != 0) {
                value = module_.OpBitcast(
                    T(Basic::U32), module_.OpBitFieldSExtract(T(Basic::I32), AsI32(raw),
                                                              ConstU32(0u), ConstU32(bits)));
            } else {
                value = raw;
            }
        } else {
            // The storage buffer is an array of dwords. Load the containing dword and extract the
            // addressed byte/halfword, then zero- or sign-extend it to the GCN result dword.
            const Sirit::Id word_address =
                module_.OpBitwiseAnd(T(Basic::U32), address, ConstU32(~3u));
            const Sirit::Id raw = ready_ != nullptr ? ReadyLoad(inst, mem, address, mem.size)
                                                   : LoadWord(inst, mem, word_address);
            const Sirit::Id shift = ready_ != nullptr ? ConstU32(0) : module_.OpIMul(
                T(Basic::U32),
                module_.OpBitwiseAnd(T(Basic::U32), address, ConstU32(3u)), ConstU32(8));
            if ((mem.flags & Ir::MemSigned) != 0) {
                value = module_.OpBitcast(
                    T(Basic::U32),
                    module_.OpBitFieldSExtract(T(Basic::I32), AsI32(raw), shift,
                                               ConstU32(bits)));
            } else {
                value = module_.OpBitFieldUExtract(T(Basic::U32), raw, shift, ConstU32(bits));
            }
        }
        if (!results.empty() && results[0] != Ir::NoValue) {
            SetValue(results[0], value, T(Basic::U32));
        }
        return true;
    }
    // BB_V2_READY_FLAT_ROOTS: an untyped dword run through a CPU-resolved V# reads its words
    // behind one guard and one wide load per chunk; a run the CPU did not resolve, and every
    // word of a run that leaves the sharp or the resolved span, keeps the per-word reader.
    if (ready_ != nullptr && ready_->flat_roots && ready_->ReadsRealData() && mem.size == 4 &&
        mem.words >= 2 && mem.words <= 4 && mem.resource_arg != Ir::NoArg) {
        const auto wide = ReadyFlatBufferWords(inst, mem, address, mem.words, false);
        if (wide[0].value != 0) {
            for (u32 word = 0; word < mem.words; ++word) {
                if (word < results.size() && results[word] != Ir::NoValue) {
                    SetValue(results[word], wide[word], T(Basic::U32));
                }
            }
            return true;
        }
    }
    if (Game::V2AccessWords() && mem.words >= 2) {
        // BB_V2_ACCESS_WORDS: one dword index for the run (see EmitScalarLoad).
        Sirit::Id buffer{};
        if (PlainWordBuffer(inst, mem, buffer)) {
            const Sirit::Id base = WordIndex(address);
            for (u32 word = 0; word < mem.words; ++word) {
                const Sirit::Id value = LoadWordAt(buffer, AddU32(base, ConstU32(word)));
                if (word < results.size() && results[word] != Ir::NoValue) {
                    SetValue(results[word], value, T(Basic::U32));
                }
            }
            return true;
        }
    }
    for (u32 word = 0; word < mem.words; ++word) {
        const Sirit::Id offset = word == 0 ? address : AddU32(address, ConstU32(word * 4));
        const Sirit::Id value = LoadWord(inst, mem, offset);
        if (word < results.size() && results[word] != Ir::NoValue) {
            SetValue(results[word], value, T(Basic::U32));
        }
    }
    return true;
}

bool Builder::EmitBufferStore(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const auto args = program_.Args(inst);
    if (stage_ == Stage::Hull && (mem.flags & (Ir::MemTyped | Ir::MemFormatted)) == 0 &&
        mem.soffset_arg != Ir::NoArg && TessFactorBuffer(args[mem.soffset_arg])) {
        return EmitHullFactorStore(inst, mem);
    }
    if (stage_ == Stage::Hull) {
        // The binder lets a hull program's store-only V# through as its factor buffer only
        // (BindablePlan): a store to guest memory would bypass the write tracking.
        return Fail("hull_buffer_store", "store outside the tess factor buffer");
    }
    // BB_LAYER_MEMORY: a paged store writes one dword through the page table (and the guest
    // mirror for the buffer copy shader); formatted and sub-dword stores have no lowering.
    const u32 paged_slot = MemSlot(inst);
    const bool paged = paged_slot != Plan::NoSlot && PagedSlot(paged_slot);
    if (paged) {
        if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
            // Whole-dword formats store through PagedStoreWord (StoreBufferDword); a byte or
            // halfword element would need a read-modify-write of the page's dword.
            Plan::BufferFormat format;
            std::string detail;
            if (FormatOfMem(inst, mem, format, detail) &&
                (format.data_format == Gcn::DataFormat::Format8 ||
                 format.data_format == Gcn::DataFormat::Format8_8 ||
                 format.data_format == Gcn::DataFormat::Format16)) {
                return Fail("paged_format", "sub-dword buffer store");
            }
        } else if (mem.size == 1 || mem.size == 2) {
            return Fail("paged_subdword", std::to_string(mem.size));
        }
    }
    if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
        Plan::BufferFormat format;
        std::string detail;
        if (!FormatOfMem(inst, mem, format, detail)) {
            return Fail("buffer_form", detail);
        }
        return EmitFormattedBufferStore(inst, mem, format);
    }
    if (stage_ == Stage::Export &&
        (mem.flags & (Ir::MemGlc | Ir::MemSlc)) == (Ir::MemGlc | Ir::MemSlc)) {
        return EmitRingStore(inst, mem);
    }
    if (stage_ == Stage::Geometry &&
        (mem.flags & (Ir::MemGlc | Ir::MemSlc)) == (Ir::MemGlc | Ir::MemSlc)) {
        return EmitGeometryStore(inst, mem);
    }
    const Sirit::Id address = BufferAddress(inst, mem);
    if (mem.size == 1 || mem.size == 2) {
        // BUFFER_STORE_BYTE/SHORT write that element, not the containing dword: a dword store
        // would clobber the neighbour bytes with the source VGPR's upper bits.
        if (mem.data_words != 1 || mem.data_arg == Ir::NoArg ||
            mem.data_arg >= args.size()) {
            return Fail("buffer_store_size", std::to_string(mem.size));
        }
        return StoreSubDword(inst, mem, address, mem.size, Value(args[mem.data_arg]));
    }
    if (UsesTableBuffer(MemSlot(inst))) {
        const u32 slot = MemSlot(inst);
        std::vector<Sirit::Id> values(mem.data_words);
        for (u32 word = 0; word < mem.data_words; ++word) {
            values[word] = AsU32(Value(args[mem.data_arg + word]));
        }
        for (u32 word = 0; word < mem.data_words; ++word) {
            const Sirit::Id offset =
                word == 0 ? address : AddU32(address, ConstU32(word * 4));
            Sirit::Id in_range{};
            const Sirit::Id pointer =
                TableRangePointer(slot, offset, 4u, T(Basic::U32), in_range);
            if (pointer.value == 0) {
                return false;
            }
            Sirit::Id merge{};
            if (!BeginStoreGuard(inst, mem, in_range, merge)) {
                return false;
            }
            module_.OpStore(pointer, values[word], spv::MemoryAccessMask::Aligned, 4u);
            EndExecGuard(merge);
        }
        return true;
    }
    const Sirit::Id buffer = BufferForMem(inst, mem);
    Sirit::Id merge{};
    if (!BeginExecGuard(inst, mem, merge)) {
        return false;
    }
    const bool guest_write = compute_ != nullptr && compute_->is_buffer_copy_shader;
    // BB_V2_ACCESS_WORDS: one dword index for the whole store run (see EmitScalarLoad). A paged
    // store keeps its byte offset (the page walker takes the guest byte address).
    const bool words =
        Game::V2AccessWords() && !paged && mem.data_words >= 2 && buffer.value != 0;
    const Sirit::Id word_index = words ? WordIndex(address) : Sirit::Id{};
    for (u32 word = 0; word < mem.data_words; ++word) {
        const Sirit::Id offset = word == 0 ? address : AddU32(address, ConstU32(word * 4));
        if (paged) {
            PagedStoreWord(paged_slot, offset, Value(args[mem.data_arg + word]),
                           guest_write);
            continue;
        }
        const Sirit::Id index = words ? AddU32(word_index, ConstU32(word))
                                      : WordIndex(offset);
        const Sirit::Id pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);
        module_.OpStore(pointer, AsU32(Value(args[mem.data_arg + word])));
    }
    EndExecGuard(merge);
    return true;
}

bool Builder::EmitRingStore(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // The export shader hands the geometry shader its vertex through the ES ring: a buffer store
    // with both coherence bits writes that ring, not guest memory (the old translator's
    // RingAccessElimination makes the same distinction). The per-vertex address is the ring
    // slot, which Vulkan's per-vertex output semantics replace; the instruction offset is the
    // attribute the geometry shader reads.
    const auto args = program_.Args(inst);
    for (u32 word = 0; word < mem.data_words; ++word) {
        const u32 offset = mem.offset + word * 4;
        if (offset % 4 != 0) {
            return Fail("export_target", "ES ring offset " + std::to_string(offset));
        }
        const Sirit::Id value = Value(args[mem.data_arg + word]);
        if (offset < 16) {
            WriteComponent(PositionOutput(), offset / 4, value);
            continue;
        }
        const u32 location = offset / 16 - 1;
        if (location >= 32) {
            return Fail("export_target", "ES ring parameter " + std::to_string(location));
        }
        const Sirit::Id var = VertexOutput(location);
        if (var.value == 0) {
            return false;
        }
        WriteComponent(var, (offset / 4) % 4, value);
    }
    return true;
}

bool Builder::EmitGeometryLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // The geometry stage reads its input vertices from the ES ring, i.e. the buffer accesses the
    // old frontend turns into GetAttribute (ir/passes/ring_access_elimination.cpp, GeometryStage).
    // The scalar offset selects one 256-byte component bucket and the index (or the offset VGPR)
    // carries the vertex's dword index; the instruction offset is not part of that address.
    if ((mem.size != 0 && mem.size != 4) || mem.words != 1) {
        return Fail("geometry_ring", "load size " + std::to_string(mem.size));
    }
    if (mem.offset != 0) {
        return Fail("geometry_ring", "ring load offset " + std::to_string(mem.offset));
    }
    const auto args = program_.Args(inst);
    u32 soffset = 0;
    if (mem.soffset_arg == Ir::NoArg ||
        !ConstantBits(program_, args[mem.soffset_arg], soffset)) {
        // Without the bucket the attribute number is a runtime value and there is no location to
        // declare; guessing a fixed one would alias two inputs.
        return Fail("geometry_ring", "ring load without a constant bucket");
    }
    const u32 bucket = soffset / 256;
    u32 vertex_arg = Ir::NoArg;
    if ((mem.flags & Ir::MemIdxen) != 0) {
        vertex_arg = mem.index_arg;
    } else if ((mem.flags & Ir::MemOffen) != 0) {
        vertex_arg = mem.address_arg;
    }
    if (vertex_arg == Ir::NoArg || vertex_arg >= args.size()) {
        return Fail("geometry_ring", "ring load without a vertex index");
    }
    const Sirit::Id vertex = module_.OpShiftRightLogical(
        T(Basic::U32), AsU32(Value(args[vertex_arg])), ConstU32(2));
    const u32 component = bucket % 4;
    Sirit::Id value{};
    if (bucket < 4) {
        value = GeometryPosition(vertex, component);
    } else {
        const u32 location = bucket / 4 - 1;
        if (location >= 32) {
            return Fail("geometry_ring", "ring input parameter " + std::to_string(location));
        }
        value = GeometryInputComponent(location, vertex, component);
    }
    if (inst.result != Ir::NoValue) {
        SetValue(inst.result, value, T(Basic::U32));
    }
    return true;
}

bool Builder::EmitGeometryStore(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // The geometry stage writes the GS-VS ring the copy shader reads. A component's ring offset
    // is the store offset rounded down to the copy shader's component stride and wrapped to the
    // output ring; `geometry_->outputs` is the copy shader's map from that offset to the output
    // the hardware vertex program exports (ir/passes/ring_access_elimination.cpp, GeometryStage).
    if (mem.size != 0 && mem.size != 4) {
        return Fail("geometry_ring", "store size " + std::to_string(mem.size));
    }
    const auto args = program_.Args(inst);
    const u32 component_stride = geometry_->ring_vertices * 4;
    const u32 output_size = geometry_->output_vertices * geometry_->dwords_per_vertex * 4;
    for (u32 word = 0; word < mem.data_words; ++word) {
        const u32 offset = mem.offset + word * 4;
        const u32 ring_offset =
            (((offset / component_stride) * component_stride) % output_size) * 16;
        const GeometryOutput* output = nullptr;
        for (const GeometryOutput& candidate : geometry_->outputs) {
            if (candidate.ring_offset == ring_offset) {
                output = &candidate;
                break;
            }
        }
        if (output == nullptr) {
            // Dropping the store would lose an output silently; the map is the caller's contract.
            return Fail("geometry_ring", "ring offset " + std::to_string(ring_offset));
        }
        const Sirit::Id value = Value(args[mem.data_arg + word]);
        if (output->position) {
            WriteComponent(PositionOutput(), output->component, value);
        } else {
            const Sirit::Id var = VertexOutput(output->location);
            if (var.value == 0) {
                return false;
            }
            WriteComponent(var, output->component, value);
        }
    }
    return true;
}

bool Builder::EmitLocalStore(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // The local shader passes the hull shader its patch attributes through LDS, 16 bytes per
    // attribute. A vertex program has no Workgroup storage, so such a store becomes an output;
    // the patch offset is the attribute and the dword within it the component. The driver runs
    // the local shader once per patch with the patch base zero, so the address must fold with
    // V1 = 0; an address that still depends on a vertex attribute has no fixed attribute number
    // and is refused.
    if (mem.kind != Ir::MemKind::SharedStore || mem.data_arg == Ir::NoArg) {
        return Fail("shared_or_atomic", "local stage memory form");
    }
    const auto args = program_.Args(inst);
    u32 address = 0;
    const u32 address_value =
        mem.address_arg != Ir::NoArg ? args[mem.address_arg] : Ir::NoValue;
    if (!ConstantBits(program_, address_value, address, 0, true)) {
        const std::string_view name =
            mem.name < program_.mem_names.size()
                ? std::string_view(program_.mem_names[mem.name])
                : std::string_view("?");
        return Fail("shared_or_atomic", std::string(name) + " local store address");
    }
    const u32 bytes = mem.size != 0 ? mem.size : 4;
    const u32 element_words = (bytes + 3) / 4;
    const bool dual = (mem.flags & Ir::MemDual) != 0;
    // DS_WRITE2 offsets are in elements; the ST64 forms scale them by another 64.
    const u32 scale = bytes * ((mem.flags & Ir::MemStride) != 0 ? 64u : 1u);
    u32 data = mem.data_arg;
    for (u32 lane = 0; lane < (dual ? 2u : 1u); ++lane) {
        if (data + element_words > args.size()) {
            return Fail("shared_or_atomic", "local store data operands");
        }
        const u32 offset = address + (dual ? u32(lane == 0 ? mem.ds_offset0 : mem.ds_offset1) *
                                                 scale
                                           : u32(mem.ds_offset));
        for (u32 word = 0; word < element_words; ++word) {
            const u32 component = offset + word * 4;
            if (component % 4 != 0) {
                return Fail("shared_or_atomic",
                            "local store offset " + std::to_string(component));
            }
            const u32 location = component / 16;
            if (location >= 32) {
                return Fail("export_param", "LS patch attribute " + std::to_string(location));
            }
            const Sirit::Id var = VertexOutput(location);
            if (var.value == 0) {
                return false;
            }
            WriteComponent(var, (component / 4) % 4, Value(args[data + word]));
        }
        data += element_words;
    }
    return true;
}

Sirit::Id Builder::ImageCoordinate(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                                   const ImageSpecialization* spec, bool integer, u32 base,
                                   bool cube_sample) {
    // The coordinate arity follows the T#: 1-D (w), 1-D array (w, slice), 2-D (u, v),
    // 2-D array/cube (u, v, slice/face), 3-D (u, v, w). Without a specialization the module
    // keeps the ABI's original 2-D/2-D-array form.
    const u32 count = spec != nullptr ? ImageCoordinateCount(spec) : (arrayed ? 3u : 2u);
    const u32 layer_index = spec != nullptr && spec->dim == ImageDim::Dim1D ? 1u : 2u;
    const bool has_layer = arrayed && (spec == nullptr || spec->dim != ImageDim::Dim3D);
    const auto args = program_.Args(inst);
    std::vector<Sirit::Id> components;
    components.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const Sirit::Id raw = Value(args[mem.address_arg + base + i]);
        if (integer) {
            // OpImageFetch/OpImageWrite take integer coordinates. The vaddr already holds
            // integers; do not reinterpret or convert those bits to float.
            components.push_back(AsI32(raw));
        } else if (has_layer && i == layer_index && !cube_sample) {
            // An array slice is an integer in GCN, but the sample coordinate vector is float.
            // A cube's face component is the float `tc` the hardware produced, not a layer.
            components.push_back(module_.OpConvertSToF(T(Basic::F32), AsI32(raw)));
        } else {
            components.push_back(AsF32(raw));
        }
    }
    if (cube_sample && !integer && components.size() == 3) {
        // The old frontend's CubeCoords (resource_patching_pass.cpp): sc/tc are in [1, 2] and
        // the face carries the cube-array index * 8. To [0, 1] and face + 6 * array index.
        const Sirit::Id fixed_x = module_.OpFSub(T(Basic::F32), components[0], ConstF32(1.0f));
        const Sirit::Id fixed_y = module_.OpFSub(T(Basic::F32), components[1], ConstF32(1.0f));
        const Sirit::Id scaled =
            module_.OpFDiv(T(Basic::F32), components[2], ConstF32(8.0f));
        const Sirit::Id fixed_face = module_.OpFSub(
            T(Basic::F32), components[2],
            module_.OpFMul(T(Basic::F32), module_.OpFloor(T(Basic::F32), scaled),
                           ConstF32(2.0f)));
        components[0] = fixed_x;
        components[1] = fixed_y;
        components[2] = fixed_face;
    }
    if (count == 1) {
        // A 1-D image's coordinate is a scalar, not a one-component vector.
        return components[0];
    }
    return module_.OpCompositeConstruct(Vec(integer ? T(Basic::I32) : T(Basic::F32), count),
                                        components);
}

Sirit::Id Builder::LodValue(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                            const ImageSpecialization* spec) {
    if ((mem.image_mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0) {
        // IMAGE_SAMPLE_LZ has no LOD operand: sample level zero.
        return ConstF32(0.0f);
    }
    const u32 coordinates = spec != nullptr ? ImageCoordinateCount(spec) : (arrayed ? 3u : 2u);
    const u32 index =
        mem.address_arg + ImageModifierWords(mem.image_mods, spec) + coordinates;
    return AsF32(Value(program_.Args(inst)[index]));
}

Sirit::Id Builder::UnpackHalf(Sirit::Id bits, bool high) {
    Sirit::Id value = AsU32(bits);
    if (high) {
        value = module_.OpShiftRightLogical(T(Basic::U32), value, ConstU32(16));
    }
    const Sirit::Id low = module_.OpUConvert(T(Basic::U16), value);
    return module_.OpFConvert(T(Basic::F32), module_.OpBitcast(T(Basic::F16), low));
}

std::array<Sirit::Id, 4> Builder::SelectStorageComponents(const std::array<Sirit::Id, 4>& texel,
                                                          const Gcn::CompMapping& mapping,
                                                          Sirit::Id component_type,
                                                          bool integer) {
    const Sirit::Id zero = integer ? ConstInt(component_type, 0) : ConstF32(0.0f);
    const Sirit::Id one = integer ? ConstInt(component_type, 1) : ConstF32(1.0f);
    std::array<Sirit::Id, 4> out{};
    for (u32 i = 0; i < 4; ++i) {
        const u32 select = u32(mapping.array[i]);
        out[i] = select >= u32(Gcn::CompSwizzle::Red)
                     ? texel[select - u32(Gcn::CompSwizzle::Red)]
                     : (select == u32(Gcn::CompSwizzle::One) ? one : zero);
    }
    return out;
}

Sirit::Id Builder::UnpackColor16(Sirit::Id bits, bool high, u32 mrt, Sirit::Id direct) {
    // A compressed EXP writes two 16-bit components per source VGPR; how they decode is the
    // color target's export format, which the draw supplies as a specialization constant (the
    // same value the old frontend's AbiV2::Unpack2x16Spec selects on). The module's MRT output
    // is float, which is also what Vulkan expects for 16-bit unorm/snorm attachments.
    const Sirit::Id word = AsU32(bits);
    const Sirit::Id format = SpecConstantU32(Shader::AbiV2::ColorExportFormatSpecId(mrt));
    const auto component = [&](Sirit::Id vector) {
        return module_.OpCompositeExtract(T(Basic::F32), vector, high ? 1u : 0u);
    };
    Sirit::Id result = UnpackHalf(word, high);
    const auto select = [&](::Gcn::ShaderExportFormat value, Sirit::Id vector) {
        const Sirit::Id match = module_.OpIEqual(T(Basic::Bool), format, ConstU32(u32(value)));
        result = module_.OpSelect(T(Basic::F32), match, component(vector), result);
    };
    select(::Gcn::ShaderExportFormat::ABGR_UNORM16,
           module_.OpUnpackUnorm2x16(Vec(T(Basic::F32), 2), word));
    select(::Gcn::ShaderExportFormat::ABGR_SNORM16,
           module_.OpUnpackSnorm2x16(Vec(T(Basic::F32), 2), word));
    if (direct.value != 0) {
        // BB_V2_EXPORT_F16_DIRECT: an ABGR_FP16 target stores the float the guest packed with
        // V_CVT_PKRTZ_F16_F32, so the pair's source is the exported component and the f16
        // round trip disappears once the specialization constant folds the other arm away.
        const Sirit::Id fp16 = module_.OpIEqual(
            T(Basic::Bool), format, ConstU32(u32(::Gcn::ShaderExportFormat::ABGR_FP16)));
        result = module_.OpSelect(T(Basic::F32), fp16, direct, result);
    }
    return result;
}

Sirit::Id Builder::DegammaChannel(Sirit::Id value) {
    // The old frontend's ApplyGammaToLinear (ir/reinterpret.h): a value above 0.04045 follows
    // the sRGB curve; below it is a straight divide by 12.92. The divide is a multiply by the
    // reciprocal, exactly as the v1 IR emits it.
    const Sirit::Id curve = module_.OpPow(
        T(Basic::F32),
        module_.OpFMul(T(Basic::F32),
                       module_.OpFAdd(T(Basic::F32), value, ConstF32(0.055f)),
                       ConstF32(1.0f / 1.055f)),
        ConstF32(2.4f));
    const Sirit::Id linear = module_.OpFMul(T(Basic::F32), value, ConstF32(1.0f / 12.92f));
    return module_.OpSelect(
        T(Basic::F32),
        module_.OpFOrdGreaterThan(T(Basic::Bool), value, ConstF32(0.04045f)), curve, linear);
}

Sirit::Id Builder::ForceDegamma(Sirit::Id vector) {
    // Alpha is linear in both spaces and stays as the sample returned it.
    const std::array<Sirit::Id, 4> channels{
        DegammaChannel(module_.OpCompositeExtract(T(Basic::F32), vector, 0u)),
        DegammaChannel(module_.OpCompositeExtract(T(Basic::F32), vector, 1u)),
        DegammaChannel(module_.OpCompositeExtract(T(Basic::F32), vector, 2u)),
        module_.OpCompositeExtract(T(Basic::F32), vector, 3u)};
    return module_.OpCompositeConstruct(Vec(T(Basic::F32), 4), channels);
}

void Builder::ExtractImageDmask(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id vec,
                                Sirit::Id sampled_type, const ImageSpecialization* word_spec) {
    const std::vector<u32> results = MemResults(inst.imm);
    u32 word = 0;
    for (u32 component = 0; component < 4; ++component) {
        if ((mem.dmask & (1u << component)) == 0) {
            continue;
        }
        const Sirit::Id scalar = module_.OpCompositeExtract(sampled_type, vec, component);
        if (word < results.size() && results[word] != Ir::NoValue) {
            SetValue(results[word], ImageResultBits(scalar, word_spec), T(Basic::U32));
        }
        ++word;
    }
}

Builder::ImageOffset Builder::ParseImageOffset(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                               const ImageSpecialization* spec, u32 offset_index) {
    const auto args = program_.Args(inst);
    if (mem.address_arg + offset_index >= args.size()) {
        Fail("image_offset", "offset operand is missing");
        return {};
    }
    const u32 word = args[mem.address_arg + offset_index];
    u32 bits = 0;
    // The offset has the spatial dimensions only: a 2-D array sample takes vec3
    // coordinates but a 2-component offset; a 1-D image takes a scalar.
    const u32 offset_components = spec != nullptr ? ImageSpatialDimensions(spec) : 2u;
    if (ConstantBits(program_, word, bits)) {
        std::vector<Sirit::Id> fields;
        fields.reserve(offset_components);
        for (u32 i = 0; i < offset_components; ++i) {
            const s32 field = s32((bits >> (i * 8)) & 0x3Fu);
            const s32 sign_extended = field >= 32 ? field - 64 : field;
            fields.push_back(ConstInt(T(Basic::I32), u32(sign_extended)));
        }
        if (offset_components == 1) {
            return {fields[0], true};
        }
        // ConstOffset must be a constant object: OpCompositeConstruct of constants is
        // not constant, so use OpConstantComposite for the packed-field vector.
        return {module_.ConstantComposite(Vec(T(Basic::I32), offset_components), fields), true};
    }
    // A runtime packed offset: no ConstOffset (SPIR-V requires a constant there). A
    // gather passes the fields as the Offset operand; a sample folds them into its
    // normalized coordinate below (SPIR-V allows Offset only on gathers).
    const Sirit::Id packed = AsU32(Value(args[mem.address_arg + offset_index]));
    const auto field = [&](u32 bit) {
        Sirit::Id value = module_.OpShiftRightLogical(T(Basic::U32), packed, ConstU32(bit));
        value = module_.OpBitwiseAnd(T(Basic::U32), value, ConstU32(0x3Fu));
        value = module_.OpShiftLeftLogical(T(Basic::U32), value, ConstU32(26));
        return module_.OpShiftRightArithmetic(T(Basic::I32), AsI32(value), ConstU32(26));
    };
    std::vector<Sirit::Id> fields;
    fields.reserve(offset_components);
    for (u32 i = 0; i < offset_components; ++i) {
        fields.push_back(field(i * 8));
    }
    if (offset_components == 1) {
        return {fields[0], false};
    }
    return {module_.OpCompositeConstruct(Vec(T(Basic::I32), offset_components), fields), false};
}

Sirit::Id Builder::LoadSampledImage(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                    const ImageCtx& ctx, u32& sampler_slot) {
    sampler_slot = plan_.node_sampler_slots[inst.imm];
    const auto args = program_.Args(inst);
    Sirit::Id sampler{};
    if (ready_ != nullptr) {
        sampler = ReadyLoadSampler(inst, mem, sampler_slot);
        if (sampler.value == 0) {
            return {};
        }
    } else if (sampler_slot == Plan::NoSlot) {
        const u32 sampler_root =
            mem.sampler_arg != Ir::NoArg && mem.sampler_arg < args.size()
                ? ConstantRoot(args[mem.sampler_arg])
                : 0xFFFFFFFFu;
        sampler = module_.OpLoad(module_.TypeSampler(), FallbackSampler(sampler_root));
    } else {
        // A dynamic image keeps its full fallback descriptor, but a traced S# must still be
        // the one bound: using FallbackSampler here would silently change sampler state.
        sampler = LoadSampler(sampler_slot);
    }
    const Sirit::Id sampled = module_.OpSampledImage(
        module_.TypeSampledImage(ctx.image_type), ctx.image, sampler);
    // BB_V2_READY_UNIFORM_INDEX: with both descriptors from wave-uniform sharp operands the
    // sampled image is uniform too; the NonUniform decoration would only force the driver's
    // waterfall around the sample. A non-uniform sharp keeps the old decoration.
    if (ready_ != nullptr &&
        !(ready_->uniform_index && ReadySharpUniform(inst, mem, false) &&
          ReadySharpUniform(inst, mem, true))) {
        module_.Decorate(sampled, spv::Decoration::NonUniform);
    }
    return sampled;
}

Sirit::Id Builder::ScaleUnnormalizedCoord(const ImageCtx& ctx, Sirit::Id coordinate) {
    module_.AddCapability(spv::Capability::ImageQuery);
    const u32 spatial = ctx.spec != nullptr ? ImageSpatialDimensions(ctx.spec) : 2u;
    const u32 count =
        ctx.spec != nullptr ? ImageCoordinateCount(ctx.spec) : (ctx.arrayed ? 3u : 2u);
    // OpImageQuerySizeLod's result has one component per spatial dimension plus the
    // array layer: the coordinate arity, not the spatial one (a cube T# is a 2-D array
    // view). A 1-D array's extent is the first component of a vec2.
    const Sirit::Id size = module_.OpImageQuerySizeLod(
        count == 1 ? T(Basic::U32) : Vec(T(Basic::U32), count), ctx.image, ConstU32(0));
    const auto extent = [&](u32 dimension) {
        return module_.OpConvertUToF(
            T(Basic::F32),
            count == 1 ? size
                       : module_.OpCompositeExtract(T(Basic::U32), size, dimension));
    };
    if (count == 1) {
        return module_.OpFDiv(T(Basic::F32), coordinate, extent(0));
    }
    // The array layer/cube face is an index, not a spatial coordinate: it keeps the
    // value the emitter already converted.
    std::vector<Sirit::Id> components;
    components.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        Sirit::Id value = module_.OpCompositeExtract(T(Basic::F32), coordinate, i);
        if (i < spatial) {
            value = module_.OpFDiv(T(Basic::F32), value, extent(i));
        }
        components.push_back(value);
    }
    return module_.OpCompositeConstruct(Vec(T(Basic::F32), count), components);
}

bool Builder::EmitImage(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const u32 slot = plan_.node_slots[inst.imm];
    const bool fallback = slot == Plan::NoSlot || slot >= plan_.resources.size();
    if (fallback && mem.kind == Ir::MemKind::ImageStore) {
        return Fail("dynamic_resource", "storage image");
    }
    const Plan::Resource* resource = fallback ? nullptr : &plan_.resources[slot];
    const ImageSpecialization* spec = fallback ? nullptr : ImageSpec(resource->slot);
    const bool arrayed = fallback ? (mem.flags & Ir::MemDa) != 0
                                  : (resource->usage & Plan::UsageArray) != 0;
    const u32 mods = mem.image_mods;
    const u32 modifier_words = ImageModifierWords(mods, spec);
    // _CL's clamp word is the VADDR dword after the coordinates. GCN cl is a *minimum* LOD
    // (`cl` may not be finer than the computed level); SPIR-V MinLod is the same bound, but the
    // translator has no shaderResourceMinLod flag and the v1 frontend's PatchImageArgs consumes
    // the operand without reading it, so this module keeps the v1 result and never loads it.
    const bool lod_clamp = (mods & MimgBit(GcnV2::MimgModifier::LodClamp)) != 0;
    (void)lod_clamp;
    const bool integer_coordinate =
        mem.kind == Ir::MemKind::ImageLoad || mem.kind == Ir::MemKind::ImageStore;
    // Only a sampled cube T# needs the GCN (ma, sc, tc) face conversion; a fetch/store of the
    // same 2-D array view takes (u, v, face) integers as they are.
    const bool sampled = mem.kind == Ir::MemKind::ImageSample ||
                         mem.kind == Ir::MemKind::ImageGather;
    const bool cube_sample = spec != nullptr && spec->cube && sampled;
    // Loads and stores have no modifier block; samples and gathers put it before the coordinates.
    const u32 coordinate_base = integer_coordinate ? 0 : modifier_words;
    const Sirit::Id coordinate = ImageCoordinate(inst, mem, arrayed, spec, integer_coordinate,
                                                 coordinate_base, cube_sample);
    const Sirit::Id sampled_type = ImageSampledType(spec);
    const Sirit::Id image_type =
        fallback ? module_.TypeImage(T(Basic::F32), spv::Dim::Dim2D, 1, false, false, 1,
                                     spv::ImageFormat::Unknown)
                 : ImageType(*resource);
    const Sirit::Id image =
        ready_ != nullptr
            ? ReadyLoadImage(inst, mem, slot, image_type)
            : (fallback ? module_.OpLoad(image_type, FallbackImage(DescriptorRoot(inst, mem)))
                        : LoadImage(slot, image_type));
    if (image.value == 0) {
        return false;
    }
    const ImageCtx ctx{slot, resource, spec, arrayed, mods, coordinate, sampled_type, image_type,
                       image};
    switch (mem.kind) {
    case Ir::MemKind::ImageQuery:
        return EmitImageQuery(inst, mem, ctx);
    case Ir::MemKind::ImageSample:
    case Ir::MemKind::ImageGather:
        return EmitImageSampleOrGather(inst, mem, ctx);
    case Ir::MemKind::ImageLoad:
    case Ir::MemKind::ImageStore:
        return EmitImageLoadStore(inst, mem, ctx);
    default:
        return Fail("image_kind", "unsupported image operation");
    }
}

bool Builder::EmitImageQuery(const Ir::Inst& inst, const Ir::MemInfo& mem, const ImageCtx& ctx) {
    // OpImageQuerySizeLod/OpImageQueryLevels/OpImageQueryLod all declare the ImageQuery
    // capability (the query opcodes are not available with Shader alone).
    module_.AddCapability(spv::Capability::ImageQuery);
    const std::string_view name =
        mem.name < program_.mem_names.size() ? std::string_view(program_.mem_names[mem.name])
                                             : std::string_view("?");
    const std::vector<u32> results = MemResults(inst.imm);
    const auto store = [&](u32 word, Sirit::Id value) {
        if (word < results.size() && results[word] != Ir::NoValue) {
            SetValue(results[word], NoteType(value, T(Basic::U32)), T(Basic::U32));
        }
    };
    if (name.starts_with("IMAGE_GET_RESINFO")) {
        const auto args = program_.Args(inst);
        const Sirit::Id lod = AsU32(Value(args[mem.address_arg]));
        // OpImageQuerySizeLod returns one component per dimension plus the array layer
        // (a 1-D image's result is a scalar). The RESINFO words stay (width, height,
        // depth/layers, mips), as the old backend's EmitImageQueryDimensions writes them.
        const u32 dimensions = ctx.spec != nullptr ? ImageCoordinateCount(ctx.spec)
                                                   : (ctx.arrayed ? 3u : 2u);
        const Sirit::Id size = module_.OpImageQuerySizeLod(
            dimensions == 1 ? T(Basic::U32) : Vec(T(Basic::U32), dimensions), ctx.image, lod);
        const auto component = [&](u32 index) {
            return module_.OpCompositeExtract(T(Basic::U32), size, index);
        };
        const Sirit::Id width = dimensions == 1 ? size : component(0);
        const Sirit::Id height = dimensions >= 2 ? component(1) : ConstU32(0);
        const Sirit::Id depth = dimensions >= 3 ? component(2) : ConstU32(0);
        const Sirit::Id levels = module_.OpImageQueryLevels(T(Basic::U32), ctx.image);
        const std::array<Sirit::Id, 4> components{width, height, depth, levels};
        // DMASK bits for RESINFO name the components: width, height, depth, mip count.
        // The result words are written densely in that bit order.
        u32 word = 0;
        for (u32 bit = 0; bit < 4; ++bit) {
            if ((mem.dmask & (1u << bit)) != 0) {
                store(word++, components[bit]);
            }
        }
        return true;
    }
    u32 sampler_slot = 0;
    const Sirit::Id sampled = LoadSampledImage(inst, mem, ctx, sampler_slot);
    if (sampled.value == 0) {
        return false;
    }
    const Sirit::Id coordinate =
        ImageCoordinate(inst, mem, ctx.arrayed, ctx.spec, false, 0, false);
    // OpImageQueryLod's coordinate has the image's dimensionality: a scalar for 1-D, a vec2
    // for 2-D and a vec3 for 2-D array/3-D/cube. Its result is the vec2 (lod, grad).
    const u32 lod_coordinates = ctx.spec != nullptr ? ImageCoordinateCount(ctx.spec)
                                                    : (ctx.arrayed ? 3u : 2u);
    const Sirit::Id lod = module_.OpImageQueryLod(
        lod_coordinates == 1 ? T(Basic::F32) : Vec(T(Basic::F32), lod_coordinates), sampled,
        coordinate);
    u32 word = 0;
    for (u32 bit = 0; bit < 2; ++bit) {
        if ((mem.dmask & (1u << bit)) == 0) {
            continue;
        }
        const Sirit::Id scalar = module_.OpCompositeExtract(T(Basic::F32), lod, bit);
        store(word++, module_.OpBitcast(T(Basic::U32), scalar));
    }
    return true;
}

bool Builder::EmitImageSampleOrGather(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                      const ImageCtx& ctx) {
    u32 sampler_slot = 0;
    const Sirit::Id sampled = LoadSampledImage(inst, mem, ctx, sampler_slot);
    if (sampled.value == 0) {
        return false;
    }
    const SamplerSpecialization* smp_spec =
        sampler_slot == Plan::NoSlot ? nullptr : SamplerSpec(sampler_slot);
    // The old frontend folds an S# FORCE_UNNORMALIZED into the coordinate path: each
    // spatial coordinate is divided by the level-0 extent before the sample
    // (resource_patching_pass.cpp, sample_coord). The host sampler ignores the bit (the v1
    // sampler is created with unnormalizedCoordinates=false), so the module scales.
    const Sirit::Id sample_coordinate =
        (smp_spec != nullptr && smp_spec->force_unnormalized)
            ? ScaleUnnormalizedCoord(ctx, ctx.coordinate)
            : ctx.coordinate;
    const bool has_offset = (ctx.mods & MimgBit(GcnV2::MimgModifier::Offset)) != 0;
    const bool has_pcf = (ctx.mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0;
    // The old frontend's PatchImageSample decodes the RGB of a FORCE_DEGAMMA S# unless the
    // T# is sRGB itself (resource_patching_pass.cpp:806); integer texels carry no gamma.
    const bool force_degamma = smp_spec != nullptr && smp_spec->force_degamma &&
                               !(ctx.spec != nullptr && ctx.spec->is_srgb);
    const bool float_samples = ctx.spec == nullptr || ctx.spec->sample == ImageSampleClass::Float;
    // The old frontend applies the T# conversion and then replaces the result with the
    // degamma of the raw sample (resource_patching_pass.cpp:805-807), so the two never
    // compose; a depth-compare result is a float in [0,1], not a texel, either.
    const bool no_conversion = (force_degamma && float_samples) || has_pcf;
    ImageOffset offset{};
    if (has_offset) {
        offset = ParseImageOffset(inst, mem, ctx.spec, 0);
        if (offset.value.value == 0) {
            return false;
        }
    }
    if (mem.kind == Ir::MemKind::ImageGather) {
        return EmitImageGather(inst, mem, ctx, sampled, sample_coordinate, offset, has_offset,
                               force_degamma, float_samples, no_conversion);
    }
    return EmitImageSample(inst, mem, ctx, sampled, sample_coordinate, offset, has_offset,
                           force_degamma, float_samples, no_conversion);
}

bool Builder::EmitImageGather(const Ir::Inst& inst, const Ir::MemInfo& mem, const ImageCtx& ctx,
                              Sirit::Id sampled, Sirit::Id sample_coordinate,
                              const ImageOffset& offset, bool has_offset, bool force_degamma,
                              bool float_samples, bool no_conversion) {
    const auto args = program_.Args(inst);
    const auto argument = [&](u32 index) { return Value(args[mem.address_arg + index]); };
    const bool has_bias = (ctx.mods & MimgBit(GcnV2::MimgModifier::LodBias)) != 0;
    const bool has_pcf = (ctx.mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0;
    const bool level0 = (ctx.mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0;
    const u32 compare_index = (has_offset ? 1u : 0u) + (has_bias ? 1u : 0u);
    // dmask names the single channel to gather; the four result words are four
    // texels, not four channels. The gate requires exactly one dmask bit.
    const u32 channel = std::countr_zero(u32(mem.dmask));
    if (level0) {
        // Core SPIR-V has no level operand on OpImageGather; the AMD extension that
        // adds one is not declared. IMAGE_GATHER4[_C]_LZ is the whole gather corpus:
        // level zero, no derivatives. Emulate it with four explicit-LOD samples at the
        // centres of the four texels. The bound sampler keeps its addressing (wrap,
        // clamp, border) and compare op; the plan marks the use UsageGatherLevelZero so
        // the binder clones the S# with point xy filters (a linear tap at a centre is
        // only approximately the texel for a non-power-of-two extent), max aniso 1,
        // minLod 0 and force_unnormalized clear. Then a point sample at a texel centre
        // returns exactly that texel, and a point depth sample exactly that compare.
        // The four samples cost four texture operations instead of one gather.
        if ((mem.image_mods & (MimgBit(GcnV2::MimgModifier::LodBias) |
                               MimgBit(GcnV2::MimgModifier::Derivative) |
                               MimgBit(GcnV2::MimgModifier::Lod))) != 0) {
            return Fail("image_modifier", "gather LZ with an LOD operand");
        }
        module_.AddCapability(spv::Capability::ImageQuery);
        // A cube T# is a 2-D array view, so its size and texel coordinates carry the
        // face as the third component exactly like an arrayed 2-D image.
        const bool layered = ctx.arrayed || (ctx.spec != nullptr && ctx.spec->cube);
        const u32 dimensions = layered ? 3 : 2;
        const Sirit::Id size = module_.OpImageQuerySizeLod(
            Vec(T(Basic::U32), dimensions), ctx.image, ConstU32(0));
        const Sirit::Id width = module_.OpConvertUToF(
            T(Basic::F32), module_.OpCompositeExtract(T(Basic::U32), size, 0));
        const Sirit::Id height = module_.OpConvertUToF(
            T(Basic::F32), module_.OpCompositeExtract(T(Basic::U32), size, 1));
        Sirit::Id t_x = module_.OpCompositeExtract(T(Basic::F32), sample_coordinate, 0);
        Sirit::Id t_y = module_.OpCompositeExtract(T(Basic::F32), sample_coordinate, 1);
        if ((mem.flags & Ir::MemUnrm) == 0) {
            // Normalized coordinates: the texel index is u * size. UNRM coordinates
            // are already in texels; either way the sample coordinates emitted below
            // are normalized, so the binder clears the S# force-unnormalized bit.
            t_x = module_.OpFMul(T(Basic::F32), t_x, width);
            t_y = module_.OpFMul(T(Basic::F32), t_y, height);
        }
        t_x = module_.OpFSub(T(Basic::F32), t_x, ConstF32(0.5f));
        t_y = module_.OpFSub(T(Basic::F32), t_y, ConstF32(0.5f));
        if (has_offset) {
            const Sirit::Id off_x = module_.OpConvertSToF(
                T(Basic::F32), module_.OpCompositeExtract(T(Basic::I32), offset.value, 0));
            const Sirit::Id off_y = module_.OpConvertSToF(
                T(Basic::F32), module_.OpCompositeExtract(T(Basic::I32), offset.value, 1));
            t_x = module_.OpFAdd(T(Basic::F32), t_x, off_x);
            t_y = module_.OpFAdd(T(Basic::F32), t_y, off_y);
        }
        const Sirit::Id base_x = module_.OpFloor(T(Basic::F32), t_x);
        const Sirit::Id base_y = module_.OpFloor(T(Basic::F32), t_y);
        const Sirit::Id layer =
            layered ? module_.OpCompositeExtract(T(Basic::F32), ctx.coordinate, 2) : Sirit::Id{};
        const Sirit::Id dref = has_pcf ? AsF32(argument(compare_index)) : Sirit::Id{};
        const auto centre = [&](Sirit::Id base, Sirit::Id extent, u32 delta) {
            const Sirit::Id value = module_.OpFAdd(
                T(Basic::F32), base, ConstF32(0.5f + static_cast<float>(delta)));
            return module_.OpFDiv(T(Basic::F32), value, extent);
        };
        const std::vector<u32> results = MemResults(inst.imm);
        for (u32 texel = 0; texel < 4; ++texel) {
            // GCN and SPIR-V both order the footprint as (0,0), (1,0), (0,1), (1,1).
            const u32 dx = texel & 1u;
            const u32 dy = texel >> 1;
            std::vector<Sirit::Id> components{centre(base_x, width, dx),
                                              centre(base_y, height, dy)};
            if (layered) {
                components.push_back(layer);
            }
            const Sirit::Id at =
                module_.OpCompositeConstruct(Vec(T(Basic::F32), dimensions), components);
            Sirit::Id value{};
            if (has_pcf) {
                value = module_.OpImageSampleDrefExplicitLod(
                    T(Basic::F32), sampled, at, dref,
                    spv::ImageOperandsMask::Lod, ConstF32(0.0f));
            } else {
                const Sirit::Id texels = module_.OpImageSampleExplicitLod(
                    Vec(ctx.sampled_type, 4), sampled, at,
                    spv::ImageOperandsMask::Lod, ConstF32(0.0f));
                value = module_.OpCompositeExtract(ctx.sampled_type, texels, channel);
            }
            // Four texels of one channel: a vec4-wide ForceDegamma would read the
            // fourth texel as alpha, so each sampled texel is decoded on its own.
            if (force_degamma && float_samples && !has_pcf) {
                value = DegammaChannel(value);
            }
            if (texel < results.size() && results[texel] != Ir::NoValue) {
                SetValue(results[texel], ImageResultBits(value, no_conversion ? nullptr : ctx.spec),
                         T(Basic::U32));
            }
        }
        return true;
    }
    if (stage_ != Stage::Fragment) {
        // A vertex program has no derivatives; the hardware samples level zero, but
        // OpImageGather would still need an explicit Lod operand. Not seen in the
        // corpus; refuse rather than emit a sample at an unknown level.
        return Fail("image_stage", "gather outside a fragment program");
    }
    spv::ImageOperandsMask mask = spv::ImageOperandsMask::MaskNone;
    std::vector<Sirit::Id> operands;
    if (has_offset) {
        // The Offset image operand on a gather needs ImageGatherExtended whatever the
        // operand's constness (SPIR-V: the capability covers Offset and ConstOffsets).
        module_.AddCapability(spv::Capability::ImageGatherExtended);
        mask = spv::ImageOperandsMask::Offset;
        operands.push_back(offset.value);
    }
    Sirit::Id result{};
    if (has_pcf) {
        const Sirit::Id dref = AsF32(argument(compare_index));
        result = has_offset
                     ? module_.OpImageDrefGather(Vec(T(Basic::F32), 4), sampled,
                                                 sample_coordinate, dref, mask, operands)
                     : module_.OpImageDrefGather(Vec(T(Basic::F32), 4), sampled,
                                                 sample_coordinate, dref);
    } else {
        result = has_offset
                     ? module_.OpImageGather(Vec(ctx.sampled_type, 4), sampled,
                                             sample_coordinate, ConstU32(channel), mask,
                                             operands)
                     : module_.OpImageGather(Vec(ctx.sampled_type, 4), sampled,
                                             sample_coordinate, ConstU32(channel));
    }
    // A gather returns four texels, not four channels: dmask (one bit) selects the
    // channel and the four result words are the four texels in order.
    const std::vector<u32> results = MemResults(inst.imm);
    for (u32 texel = 0; texel < 4; ++texel) {
        if (texel >= results.size() || results[texel] == Ir::NoValue) {
            continue;
        }
        const Sirit::Id scalar = module_.OpCompositeExtract(
            has_pcf ? T(Basic::F32) : ctx.sampled_type, result, texel);
        const Sirit::Id converted =
            force_degamma && float_samples && !has_pcf ? DegammaChannel(scalar) : scalar;
        SetValue(results[texel],
                 ImageResultBits(converted, no_conversion ? nullptr : ctx.spec), T(Basic::U32));
    }
    return true;
}

bool Builder::EmitImageSample(const Ir::Inst& inst, const Ir::MemInfo& mem, const ImageCtx& ctx,
                              Sirit::Id sampled, Sirit::Id sample_coordinate,
                              const ImageOffset& offset, bool has_offset, bool force_degamma,
                              bool float_samples, bool no_conversion) {
    const auto args = program_.Args(inst);
    const auto argument = [&](u32 index) { return Value(args[mem.address_arg + index]); };
    const bool has_bias = (ctx.mods & MimgBit(GcnV2::MimgModifier::LodBias)) != 0;
    const bool has_pcf = (ctx.mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0;
    const bool has_deriv =
        (ctx.mods & (MimgBit(GcnV2::MimgModifier::Derivative) |
                     MimgBit(GcnV2::MimgModifier::CoarseDerivative))) != 0;
    const bool level0 = (ctx.mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0;
    const bool lod_operand = (ctx.mods & MimgBit(GcnV2::MimgModifier::Lod)) != 0;
    const bool fragment = stage_ == Stage::Fragment;
    const u32 bias_index = has_offset ? 1u : 0u;
    const u32 compare_index = (has_offset ? 1u : 0u) + (has_bias ? 1u : 0u);
    const u32 derivative_index = compare_index + (has_pcf ? 1u : 0u);
    // A runtime sample offset is in texels: the normalized coordinate gains off/extent per
    // spatial component, the same shift ConstOffset applies (and still correct when the
    // sampler's FORCE_UNNORMALIZED already divided the coordinate). The array layer/cube
    // face keeps its value. The operand itself stays off the sample.
    Sirit::Id sample_coord = sample_coordinate;
    if (has_offset && !offset.constant) {
        module_.AddCapability(spv::Capability::ImageQuery);
        const u32 spatial = ctx.spec != nullptr ? ImageSpatialDimensions(ctx.spec) : 2u;
        const u32 count =
            ctx.spec != nullptr ? ImageCoordinateCount(ctx.spec) : (ctx.arrayed ? 3u : 2u);
        // The size query has the coordinate arity (spatial components plus the layer); the
        // packed offset itself has only the spatial ones.
        const Sirit::Id size = module_.OpImageQuerySizeLod(
            count == 1 ? T(Basic::U32) : Vec(T(Basic::U32), count), ctx.image, ConstU32(0));
        const auto extent = [&](u32 dimension) {
            return module_.OpConvertUToF(
                T(Basic::F32),
                count == 1 ? size
                           : module_.OpCompositeExtract(T(Basic::U32), size, dimension));
        };
        const auto offset_component = [&](u32 dimension) {
            const Sirit::Id field =
                spatial == 1 ? offset.value
                             : module_.OpCompositeExtract(T(Basic::I32), offset.value, dimension);
            return module_.OpConvertSToF(T(Basic::F32), field);
        };
        const auto shifted = [&](u32 dimension) {
            return module_.OpFDiv(T(Basic::F32), offset_component(dimension), extent(dimension));
        };
        if (count == 1) {
            sample_coord = module_.OpFAdd(T(Basic::F32), sample_coord, shifted(0));
        } else {
            std::vector<Sirit::Id> components;
            components.reserve(count);
            for (u32 i = 0; i < count; ++i) {
                Sirit::Id value = module_.OpCompositeExtract(T(Basic::F32), sample_coord, i);
                if (i < spatial) {
                    value = module_.OpFAdd(T(Basic::F32), value, shifted(i));
                }
                components.push_back(value);
            }
            sample_coord = module_.OpCompositeConstruct(Vec(T(Basic::F32), count), components);
        }
    }
    // Bias is an implicit-LOD operand; a vertex program has no implicit LOD.
    if (has_bias && !fragment) {
        return Fail("image_stage", "bias outside a fragment program");
    }
    // The operand order is the bit order of the ImageOperands mask: Bias, Lod, Grad,
    // ConstOffset/Offset. The GCN VADDR order is different; arguments are read
    // through the explicit indexes, not through the position in this list.
    spv::ImageOperandsMask mask = spv::ImageOperandsMask::MaskNone;
    std::vector<Sirit::Id> operands;
    const auto add = [&](spv::ImageOperandsMask operand_mask, Sirit::Id value) {
        mask = static_cast<spv::ImageOperandsMask>(
            static_cast<u32>(mask) | static_cast<u32>(operand_mask));
        operands.push_back(value);
    };
    if (has_bias) {
        add(spv::ImageOperandsMask::Bias, AsF32(argument(bias_index)));
    }
    if (lod_operand) {
        add(spv::ImageOperandsMask::Lod, LodValue(inst, mem, ctx.arrayed, ctx.spec));
    } else if (!has_deriv && (level0 || !fragment)) {
        // _LZ and an implicit vertex sample both read level zero.
        add(spv::ImageOperandsMask::Lod, ConstF32(0.0f));
    }
    if (has_deriv) {
        // Derivative VGPRs are B32 in the IR; the Grad operand is float and has the
        // image's spatial dimensions (3 components, six VGPRs, for a 3-D image; a 1-D
        // image's two derivatives are scalars). _CD (coarse derivatives) takes the same
        // operands: SPIR-V Grad is the same (dPdx, dPdy) block, and the coarse rate is
        // not expressible, exactly as the v1 frontend's EmitImageGradient ignores it.
        const u32 spatial = ctx.spec != nullptr ? ImageSpatialDimensions(ctx.spec) : 2u;
        const auto derivative = [&](u32 first) -> Sirit::Id {
            if (spatial == 1) {
                return AsF32(argument(derivative_index + first));
            }
            std::vector<Sirit::Id> components;
            components.reserve(spatial);
            for (u32 i = 0; i < spatial; ++i) {
                components.push_back(AsF32(argument(derivative_index + first + i)));
            }
            return module_.OpCompositeConstruct(Vec(T(Basic::F32), spatial), components);
        };
        const Sirit::Id dx = derivative(0);
        const Sirit::Id dy = derivative(spatial);
        // Grad carries two ids under one mask bit; the second does not set a bit again.
        add(spv::ImageOperandsMask::Grad, dx);
        operands.push_back(dy);
    }
    if (has_offset && offset.constant) {
        add(spv::ImageOperandsMask::ConstOffset, offset.value);
    }
    Sirit::Id result{};
    if (has_pcf) {
        const Sirit::Id compare = AsF32(argument(compare_index));
        const bool has_lod =
            (static_cast<u32>(mask) & static_cast<u32>(spv::ImageOperandsMask::Lod)) != 0;
        if (has_lod || has_deriv) {
            result = module_.OpImageSampleDrefExplicitLod(
                T(Basic::F32), sampled, sample_coord, compare, mask, operands);
        } else {
            result = operands.empty()
                         ? module_.OpImageSampleDrefImplicitLod(T(Basic::F32), sampled,
                                                                sample_coord, compare)
                         : module_.OpImageSampleDrefImplicitLod(T(Basic::F32), sampled,
                                                                sample_coord, compare, mask,
                                                                operands);
        }
        // The compare result is returned in R, G and B; alpha is one (the old frontend's
        // IMAGE_SAMPLE_C write-back).
        result = module_.OpCompositeConstruct(Vec(T(Basic::F32), 4), result, result, result,
                                              ConstF32(1.0f));
    } else {
        const bool explicit_lod =
            (static_cast<u32>(mask) & static_cast<u32>(spv::ImageOperandsMask::Lod)) != 0;
        // An integer T# samples as uvec4/ivec4; the fetched words go to the result VGPRs
        // unchanged (ImageResultBits bitcasts an SInt texel).
        if (explicit_lod || has_deriv) {
            result = module_.OpImageSampleExplicitLod(Vec(ctx.sampled_type, 4), sampled,
                                                      sample_coord, mask, operands);
        } else {
            result = operands.empty()
                         ? module_.OpImageSampleImplicitLod(Vec(ctx.sampled_type, 4), sampled,
                                                            sample_coord)
                         : module_.OpImageSampleImplicitLod(Vec(ctx.sampled_type, 4), sampled,
                                                            sample_coord, mask, operands);
        }
    }
    if (force_degamma && float_samples) {
        // Applied after the sample, as the old frontend's PatchImageSample does; alpha is
        // linear in both spaces and keeps the sampled value.
        result = ForceDegamma(result);
    }
    ExtractImageDmask(inst, mem, result, ctx.sampled_type, no_conversion ? nullptr : ctx.spec);
    return true;
}

bool Builder::EmitImageLoadStore(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                 const ImageCtx& ctx) {
    if (mem.kind == Ir::MemKind::ImageLoad) {
        Sirit::Id result{};
        if (ctx.resource != nullptr && IsStorageImageUsage(*ctx.resource)) {
            // A storage image (Sampled=2) has no sampled type to fetch through: OpImageRead
            // takes no LOD and reads the declared 32-bit format the T# names.
            result = module_.OpImageRead(Vec(ctx.sampled_type, 4), ctx.image, ctx.coordinate);
            if (ctx.spec != nullptr && ctx.spec->storage_swizzle != 0) {
                std::array<Sirit::Id, 4> texel{};
                for (u32 i = 0; i < 4; ++i) {
                    texel[i] = module_.OpCompositeExtract(ctx.sampled_type, result, i);
                }
                const auto selected = SelectStorageComponents(
                    texel, UnpackStorageSwizzle(ctx.spec->storage_swizzle), ctx.sampled_type,
                    ctx.spec->sample != ImageSampleClass::Float);
                result = module_.OpCompositeConstruct(Vec(ctx.sampled_type, 4), selected);
            }
            ExtractImageDmask(inst, mem, result, ctx.sampled_type, ctx.spec);
            return true;
        }
        const bool explicit_load =
            (ctx.mods & MimgBit(GcnV2::MimgModifier::Lod)) != 0 ||
            (ctx.mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0;
        const Sirit::Id lod = explicit_load
                                  ? module_.OpConvertFToU(T(Basic::U32),
                                                          LodValue(inst, mem, ctx.arrayed,
                                                                   ctx.spec))
                                  : ConstU32(0);
        result = module_.OpImageFetch(Vec(ctx.sampled_type, 4), ctx.image, ctx.coordinate,
                                      spv::ImageOperandsMask::Lod, lod);
        ExtractImageDmask(inst, mem, result, ctx.sampled_type, ctx.spec);
        return true;
    }
    // Ir::MemKind::ImageStore:
    // The stored texel keeps the T#'s class: a float VGPR word is the same bits as the
    // integer the image declares, so an integer image stores AsU32/AsI32 of the word.
    const auto args = program_.Args(inst);
    const bool integer_store = ctx.spec != nullptr && ctx.spec->sample != ImageSampleClass::Float;
    const auto store_component = [&](Sirit::Id value) {
        return integer_store
                   ? (ctx.spec->sample == ImageSampleClass::SInt ? AsI32(value) : AsU32(value))
                   : AsF32(value);
    };
    const Sirit::Id zero = integer_store ? ConstInt(ctx.sampled_type, 0) : ConstF32(0.0f);
    std::vector<Sirit::Id> components;
    components.reserve(4);
    u32 word = 0;
    for (u32 component = 0; component < 4; ++component) {
        if ((mem.dmask & (1u << component)) != 0 && word < mem.data_words) {
            components.push_back(store_component(Value(args[mem.data_arg + word])));
            ++word;
        } else {
            components.push_back(zero);
        }
    }
    if (ctx.spec != nullptr && ctx.spec->storage_swizzle != 0) {
        // The texel the T#'s selects would read back as these components: the stored
        // vector goes through the inverse selects.
        const std::array<Sirit::Id, 4> written{components[0], components[1], components[2],
                                               components[3]};
        const auto stored = SelectStorageComponents(
            written, UnpackStorageSwizzle(ctx.spec->storage_swizzle).Inverse(), ctx.sampled_type,
            integer_store);
        components.assign(stored.begin(), stored.end());
    }
    Sirit::Id merge{};
    if (!BeginExecGuard(inst, mem, merge)) {
        return false;
    }
    module_.OpImageWrite(ctx.image, ctx.coordinate,
                         module_.OpCompositeConstruct(Vec(ctx.sampled_type, 4), components));
    EndExecGuard(merge);
    return true;
}

bool Builder::EmitImageAtomic(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const std::string_view name =
        mem.name < program_.mem_names.size() ? std::string_view(program_.mem_names[mem.name])
                                             : std::string_view("?");
    // Image atomics are compute-only in this slice: the texel pointer needs a concrete storage
    // image format, which only the compute gate supplies from the dispatch's T#.
    if (stage_ != Stage::Compute) {
        return Fail("image_atomic", std::string(name));
    }
    const u32 slot = MemSlot(inst);
    if (slot == Plan::NoSlot || slot >= plan_.resources.size() ||
        plan_.resources[slot].kind != Plan::ResourceKind::Image) {
        return Fail("dynamic_resource", std::string(name));
    }
    const Plan::Resource& resource = plan_.resources[slot];
    if (!IsStorageImageUsage(resource)) {
        return Fail("image_atomic", std::string(name) + " needs a storage image");
    }
    const ImageSpecialization* spec = ImageSpec(resource.slot);
    Sirit::Id scalar_type{};
    if (spec != nullptr && spec->format == ImageFormatClass::R32Uint) {
        scalar_type = T(Basic::U32);
    } else if (spec != nullptr && spec->format == ImageFormatClass::R32Sint) {
        scalar_type = T(Basic::I32);
    } else {
        // No concrete 32-bit format: SPIR-V has no texel pointer the atomic could take, and the
        // device does not request shaderImageReadWithoutFormat against one.
        return Fail("image_atomic_format", std::string(name));
    }
    constexpr std::string_view prefix = "IMAGE_ATOMIC_";
    if (!name.starts_with(prefix)) {
        return Fail("image_atomic", std::string(name));
    }
    const std::string_view token = name.substr(prefix.size());
    enum class Op : u8 { Swap, CmpSwap, Add, Sub, SMin, UMin, SMax, UMax, And, Or, Xor, Inc, Dec };
    Op op{};
    if (token == "SWAP") {
        op = Op::Swap;
    } else if (token == "CMPSWAP") {
        op = Op::CmpSwap;
    } else if (token == "ADD") {
        op = Op::Add;
    } else if (token == "SUB") {
        op = Op::Sub;
    } else if (token == "SMIN") {
        op = Op::SMin;
    } else if (token == "UMIN") {
        op = Op::UMin;
    } else if (token == "SMAX") {
        op = Op::SMax;
    } else if (token == "UMAX") {
        op = Op::UMax;
    } else if (token == "AND") {
        op = Op::And;
    } else if (token == "OR") {
        op = Op::Or;
    } else if (token == "XOR") {
        op = Op::Xor;
    } else if (token == "INC") {
        op = Op::Inc;
    } else if (token == "DEC") {
        op = Op::Dec;
    } else {
        // IMAGE_ATOMIC_FADD/FMIN/FMAX/FCMPSWAP need float atomics the device does not request.
        return Fail("image_atomic", std::string(name));
    }
    const bool implicit = op == Op::Inc || op == Op::Dec;
    const u32 data_words = op == Op::CmpSwap ? 2u : implicit ? 0u : 1u;
    const auto args = program_.Args(inst);
    if (data_words != 0 &&
        (mem.data_arg == Ir::NoArg || mem.data_arg + data_words > args.size())) {
        return Fail("memory_payload", std::string(name));
    }
    const bool arrayed = (resource.usage & Plan::UsageArray) != 0;
    const ImageSpecialization* image_spec = spec;
    const Sirit::Id coordinate =
        ImageCoordinate(inst, mem, arrayed, image_spec, true, 0u, false);
    // OpImageTexelPointer takes the image variable, not a loaded image object: its Image
    // operand is an OpTypePointer of Storage Class Image.
    const Sirit::Id image = ImageVar(slot);
    if (image.value == 0) {
        return Fail("dynamic_resource", std::string(name));
    }
    const Sirit::Id pointer = module_.OpImageTexelPointer(
        Ptr(spv::StorageClass::Image, scalar_type), image, coordinate, ConstU32(0u));
    // GCN atomics have no ordering beyond the instruction: relaxed, device scope.
    const Sirit::Id scope = ConstU32(u32(spv::Scope::Device));
    const Sirit::Id semantics = ConstU32(0u);
    const bool sint = spec->format == ImageFormatClass::R32Sint;
    const auto value = [&](u32 arg) {
        const Sirit::Id raw = Value(args[mem.data_arg + arg]);
        return sint ? AsI32(raw) : AsU32(raw);
    };
    Sirit::Id merge{}, body{}, from{};
    if (!BeginStoreGuard(inst, mem, {}, merge, &body, &from)) {
        return false;
    }
    Sirit::Id old{};
    switch (op) {
    case Op::Swap:
        old = module_.OpAtomicExchange(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::CmpSwap:
        // GCN CMPSWAP: VGPR0 is the new value, VGPR1 the comparator; SPIR-V takes them in
        // that order and the comparator last (the old backend's EmitImageAtomicCmpSwap32).
        old = module_.OpAtomicCompareExchange(scalar_type, pointer, scope, semantics, semantics,
                                              value(0), value(1));
        break;
    case Op::Add:
        old = module_.OpAtomicIAdd(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::Sub:
        old = module_.OpAtomicISub(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::SMin:
        old = module_.OpAtomicSMin(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::UMin:
        old = module_.OpAtomicUMin(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::SMax:
        old = module_.OpAtomicSMax(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::UMax:
        old = module_.OpAtomicUMax(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::And:
        old = module_.OpAtomicAnd(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::Or:
        old = module_.OpAtomicOr(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::Xor:
        old = module_.OpAtomicXor(scalar_type, pointer, scope, semantics, value(0));
        break;
    case Op::Inc:
        old = module_.OpAtomicIIncrement(scalar_type, pointer, scope, semantics);
        break;
    case Op::Dec:
        old = module_.OpAtomicIDecrement(scalar_type, pointer, scope, semantics);
        break;
    }
    const std::vector<u32> results = MemResults(inst.imm);
    if (!results.empty() && results[0] != Ir::NoValue) {
        SetValue(results[0], EndExecGuardValue(merge, body, from, ImageResultBits(old, spec)),
                 T(Basic::U32));
    } else {
        EndExecGuard(merge);
    }
    return true;
}

Sirit::Id Builder::LdsVar() {
    if (lds_var_.value != 0) {
        return lds_var_;
    }
    // The LDS window the dispatch allocated (COMPUTE_PGM_RSRC2.LDS_SIZE); every DS access of
    // the program addresses inside it. SPIR-V cannot declare an empty array, and a program
    // that uses LDS without an allocated window is refused before emission, so the fallback
    // size only keeps a bug from turning into a malformed module.
    const u32 dwords =
        compute_ != nullptr && compute_->lds_size != 0 ? (compute_->lds_size + 3) / 4 : 1;
    const Sirit::Id array = module_.TypeArray(T(Basic::U32), ConstU32(dwords));
    const Sirit::Id pointer = Ptr(spv::StorageClass::Workgroup, array);
    lds_var_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Workgroup);
    module_.Name(lds_var_, "lds");
    return lds_var_;
}

bool Builder::EmitBarrier() {
    if (stage_ != Stage::Compute && stage_ != Stage::Hull) {
        return Fail("barrier_stage", StageName(stage_));
    }
    // S_BARRIER waits for every wave of the workgroup and orders their LDS traffic. Vulkan's
    // equivalent is a workgroup execution barrier (control barriers are only legal in compute
    // and tessellation control). A hull shader's invocations all belong to one patch, and the
    // ordered traffic is the patch interface through invocation storage, so the memory scope
    // is Invocation with no extra semantics: the Vulkan environment rejects Workgroup memory
    // scope in a tessellation control shader with the GLSL450 memory model (the old backend
    // emits the same barrier).
    const Sirit::Id scope = ConstU32(u32(spv::Scope::Workgroup));
    const bool hull = stage_ == Stage::Hull;
    const Sirit::Id memory = hull ? ConstU32(u32(spv::Scope::Invocation)) : scope;
    const Sirit::Id semantics =
        hull ? ConstU32(0u)
             : ConstU32(u32(spv::MemorySemanticsMask::AcquireRelease) |
                        u32(spv::MemorySemanticsMask::WorkgroupMemory));
    module_.OpControlBarrier(scope, memory, semantics);
    return true;
}

bool Builder::EmitSwizzle(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const auto args = program_.Args(inst);
    if (args.empty()) {
        return Fail("swizzle", "missing source operand");
    }
    const u32 offset0 = mem.ds_offset0;
    const u32 offset1 = mem.ds_offset1;
    const Sirit::Id lane = SubgroupLane();
    Sirit::Id index{};
    if ((offset1 & 0x80u) != 0) {
        // Quad permute: offset0 holds four 2-bit selects, one per lane of the quad. The
        // selection stays inside the lane's quad, so it is a subgroup-local shuffle.
        const Sirit::Id quad = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(~3u));
        const Sirit::Id in_quad = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(3u));
        const Sirit::Id shift =
            module_.OpShiftLeftLogical(T(Basic::U32), in_quad, ConstU32(1));
        const Sirit::Id select = module_.OpBitFieldUExtract(
            T(Basic::U32), ConstU32(offset0), shift, ConstU32(2));
        index = module_.OpBitwiseOr(T(Basic::U32), quad, select);
    } else {
        // Bitmask mode: the hardware permutes lanes inside each 32-lane half of the wave.
        // Subgroup shuffles are confined to a subgroup; a subgroup of 32 or 64 lanes maps
        // each GCN half onto one subgroup, so the same index works for wave32 and wave64.
        const u32 and_mask = offset0 & 0x1Fu;
        const u32 or_mask = (offset0 >> 5) | ((offset1 & 0x3u) << 3);
        const u32 xor_mask = offset1 >> 2;
        const Sirit::Id half = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(~31u));
        Sirit::Id local = module_.OpBitwiseAnd(T(Basic::U32), lane, ConstU32(31u));
        local = module_.OpBitwiseAnd(T(Basic::U32), local, ConstU32(and_mask));
        local = module_.OpBitwiseOr(T(Basic::U32), local, ConstU32(or_mask));
        local = module_.OpBitwiseXor(T(Basic::U32), local, ConstU32(xor_mask));
        index = module_.OpBitwiseOr(T(Basic::U32), local, half);
    }
    module_.AddCapability(spv::Capability::GroupNonUniform);
    module_.AddCapability(spv::Capability::GroupNonUniformShuffle);
    const Sirit::Id source = AsU32(Value(args[0]));
    const Sirit::Id result = SplitComputeWave() ? WaveShuffle(source, index)
        : module_.OpGroupNonUniformShuffle(T(Basic::U32), ConstU32(3), source, index);
    SetValue(inst.result, result, T(Basic::U32));
    return true;
}

bool Builder::EmitShared(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const std::string_view name =
        mem.name < program_.mem_names.size()
            ? std::string_view(program_.mem_names[mem.name])
            : std::string_view("?");
    if (mem.space != Ir::MemSpace::Shared || (mem.flags & Ir::MemGds) != 0) {
        return Fail("shared_or_atomic", std::string(name));
    }
    const auto args = program_.Args(inst);
    const u32 bytes = mem.size != 0 ? mem.size : 4;
    const u32 element_words = (bytes + 3) / 4;
    const bool dual = (mem.flags & Ir::MemDual) != 0;
    const bool stride = (mem.flags & Ir::MemStride) != 0;
    const bool store = mem.kind == Ir::MemKind::SharedStore;
    if (bytes == 1 || bytes == 2) {
        if (store) {
            return Fail("shared_or_atomic", std::string(name) + " sub-dword store");
        }
        const bool sign = (mem.flags & Ir::MemSigned) != 0;
        const Sirit::Id lds = LdsVar();
        const Sirit::Id addr =
            module_.OpIAdd(T(Basic::U32), AsU32(Value(args[mem.address_arg])),
                           ConstU32(dual ? u32(mem.ds_offset0) : u32(mem.ds_offset)));
        const Sirit::Id index =
            module_.OpShiftRightLogical(T(Basic::U32), addr, ConstU32(2));
        const Sirit::Id pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::Workgroup, T(Basic::U32)), lds, index);
        const Sirit::Id raw = module_.OpLoad(T(Basic::U32), pointer);
        const Sirit::Id shift = module_.OpIMul(
            T(Basic::U32), module_.OpBitwiseAnd(T(Basic::U32), addr, ConstU32(3)), ConstU32(8));
        const u32 bits = bytes * 8;
        Sirit::Id value{};
        if (sign) {
            value = module_.OpBitcast(
                T(Basic::U32),
                module_.OpBitFieldSExtract(T(Basic::I32), AsI32(raw), shift, ConstU32(bits)));
        } else {
            value = module_.OpBitFieldUExtract(T(Basic::U32), raw, shift, ConstU32(bits));
        }
        const std::vector<u32> results = MemResults(inst.imm);
        if (!results.empty() && results[0] != Ir::NoValue) {
            SetValue(results[0], value, T(Basic::U32));
        }
        return true;
    }
    const Sirit::Id lds = LdsVar();
    const auto word_pointer = [&](Sirit::Id byte_addr) {
        const Sirit::Id index =
            module_.OpShiftRightLogical(T(Basic::U32), byte_addr, ConstU32(2));
        return module_.OpAccessChain(Ptr(spv::StorageClass::Workgroup, T(Basic::U32)), lds,
                                     index);
    };
    const Sirit::Id base =
        module_.OpIAdd(T(Basic::U32), AsU32(Value(args[mem.address_arg])),
                       ConstU32(dual ? 0u : u32(mem.ds_offset)));
    const u32 lanes = dual ? 2 : 1;
    // DS_READ2/WRITE2 offsets are in elements; ST64 scales them by another 64.
    const u32 scale = bytes * (stride ? 64u : 1u);
    const std::vector<u32> results = MemResults(inst.imm);
    if (store) {
        Sirit::Id merge;
        if (!BeginExecGuard(inst, mem, merge)) {
            return false;
        }
        const u32 lane_words = element_words;
        u32 data = mem.data_arg;
        for (u32 lane = 0; lane < lanes; ++lane) {
            const u32 offset = dual ? u32(lane == 0 ? mem.ds_offset0 : mem.ds_offset1) * scale
                                    : 0u;
            const Sirit::Id address =
                offset == 0 ? base : module_.OpIAdd(T(Basic::U32), base, ConstU32(offset));
            for (u32 word = 0; word < lane_words; ++word) {
                const u32 arg = data + word;
                if (arg >= args.size() || word >= mem.data_words) {
                    break;
                }
                module_.OpStore(word_pointer(module_.OpIAdd(T(Basic::U32), address,
                                                             ConstU32(word * 4))),
                                AsU32(Value(args[arg])));
            }
            data += lane_words;
        }
        EndExecGuard(merge);
        return true;
    }
    for (u32 lane = 0; lane < lanes; ++lane) {
        const u32 offset = dual ? u32(lane == 0 ? mem.ds_offset0 : mem.ds_offset1) * scale
                                : 0u;
        const Sirit::Id address =
            offset == 0 ? base : module_.OpIAdd(T(Basic::U32), base, ConstU32(offset));
        for (u32 word = 0; word < element_words; ++word) {
            const Sirit::Id value = module_.OpLoad(
                T(Basic::U32),
                word_pointer(module_.OpIAdd(T(Basic::U32), address, ConstU32(word * 4))));
            const u32 result = lane * element_words + word;
            if (result < results.size() && results[result] != Ir::NoValue) {
                SetValue(results[result], value, T(Basic::U32));
            }
        }
    }
    return true;
}

Sirit::Id Builder::SwizzledComponent(const std::array<Sirit::Id, 4>& components, u32 mrt,
                                     u32 dest) {
    // CompMapping::Map: selectors 4..7 name a source component, anything else keeps the
    // destination's own component (the old frontend's Table has Zero/One only as defaults).
    const Sirit::Id selector = SpecConstantU32(Shader::AbiV2::ColorSwizzleSpecId(mrt, dest));
    Sirit::Id result = components[dest];
    for (u32 source = 0; source < components.size(); ++source) {
        const Sirit::Id match =
            module_.OpIEqual(T(Basic::Bool), selector, ConstU32(4u + source));
        result = module_.OpSelect(T(Basic::F32), match, components[source], result);
    }
    return result;
}

Sirit::Id Builder::SourcePresent(u32 mrt, u32 source, u32 exp_mask, bool compressed) {
    const Sirit::Id format = SpecConstantU32(Shader::AbiV2::ColorExportFormatSpecId(mrt));
    if (compressed) {
        // A compressed export writes whole 16-bit pairs (R,G and B,A); the format selects the
        // unpack (half, unorm or snorm, UnpackColor16), and Zero writes nothing.
        const bool pair = source < 2 ? (exp_mask & 1) != 0 : (exp_mask & 4) != 0;
        return module_.OpLogicalAnd(
            T(Basic::Bool), ConstBool(pair),
            module_.OpINotEqual(T(Basic::Bool), format,
                                ConstU32(u32(::Gcn::ShaderExportFormat::Zero))));
    }
    if (((exp_mask >> source) & 1) == 0) {
        return ConstBool(false);
    }
    // An uncompressed export keeps the components its format names (frontend export.cpp
    // ExportedComponents). The format is draw state: one module serves every 32-bit target.
    Sirit::Id present = ConstBool(false);
    for (const auto& [value, mask] :
         {std::pair{u32(::Gcn::ShaderExportFormat::R_32), 0x1u},
          std::pair{u32(::Gcn::ShaderExportFormat::GR_32), 0x3u},
          std::pair{u32(::Gcn::ShaderExportFormat::AR_32), 0x9u},
          std::pair{u32(::Gcn::ShaderExportFormat::ABGR_32), 0xFu},
          std::pair{u32(::Gcn::ShaderExportFormat::ABGR_FP16), 0xFu}}) {
        const Sirit::Id match =
            module_.OpIEqual(T(Basic::Bool), format, ConstU32(value));
        present = module_.OpSelect(T(Basic::Bool), match,
                                   ConstBool(((mask >> source) & 1) != 0), present);
    }
    return present;
}

bool Builder::EmitExport(const Ir::Block& block, const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const u32 target = mem.exp_target;
    const auto args = program_.Args(inst);
    if (stage_ == Stage::Fragment && (mem.flags & Ir::MemVm) != 0 && block.divergent) {
        // "Valid mask": a lane outside EXEC at the export writes nothing. The old frontend puts
        // a discard before the stores for exactly this flag (frontend/translate/export.cpp:211);
        // demoting the invocation is the same operation in a per-lane module (and keeps
        // derivatives defined, as the old backend's EmitDiscard does).
        // Only a divergent block needs it: the CFG analysis leaves a block uniform when no path
        // narrows EXEC, so every lane is active there. The old path's SSA reach gives the same
        // result (its GetExec folds to the prologue's all-ones SetExec and the discard is
        // dropped). A demote in a shader whose EXEC is always full disables RADV's early depth
        // test for the whole pipeline and costs overdraw; that is not the GCN semantics.
        if (mem.exec_arg == Ir::NoArg || mem.exec_arg >= args.size()) {
            return Fail("export_vm", "missing EXEC mask");
        }
        module_.AddExtension("SPV_EXT_demote_to_helper_invocation");
        module_.AddCapability(spv::Capability::DemoteToHelperInvocation);
        const Sirit::Id exec = AsU64(Value(args[mem.exec_arg]));
        const Sirit::Id lane = module_.OpUConvert(T(Basic::U64), SubgroupLane());
        const Sirit::Id bit = module_.OpBitwiseAnd(
            T(Basic::U64), module_.OpShiftRightLogical(T(Basic::U64), exec, lane), ConstU64(1));
        const Sirit::Id active = module_.OpINotEqual(T(Basic::Bool), bit, ConstU64(0));
        const Sirit::Id inactive_label{module_.OpLabel()};
        const Sirit::Id merge_label{module_.OpLabel()};
        module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(active, merge_label, inactive_label);
        AddLabel(inactive_label);
        module_.OpDemoteToHelperInvocationEXT();
        module_.OpBranch(merge_label);
        AddLabel(merge_label);
        // Later code of this IR block now sits in the merge: a successor's phi must name it,
        // not the block's entry label.
        block_exit_labels_[current_block_] = merge_label;
    }
    if (mem.exp_en == 0) {
        return true;
    }
    u32 data = mem.data_arg;
    const auto component = [&](u32 index) -> Sirit::Id {
        return Value(args[data + index]);
    };
    const auto write = [&](Sirit::Id var, u32 component_index, Sirit::Id value) {
        if (var.value != 0) {
            WriteComponent(var, component_index, value);
        }
    };
    if (target >= 13 && target <= 15) {
        if (exports_ == nullptr) {
            // The map is draw state; a module built without it cannot know what the components
            // mean, and dropping them would lose point size or clip/cull distances silently.
            return Fail("export_target", std::to_string(target));
        }
        if (!IsVertexOutput(stage_)) {
            return Fail("export_stage", "system output outside a vertex program");
        }
        if ((mem.flags & Ir::MemCompr) != 0) {
            return Fail("export_target", "compressed target " + std::to_string(target));
        }
        const auto& outputs = exports_->position[target - 13];
        for (u32 component_index = 0; component_index < 4; ++component_index) {
            if ((mem.exp_en & (1u << component_index)) == 0) {
                continue;
            }
            switch (outputs[component_index].output) {
            case ExportOutput::None:
                break;
            case ExportOutput::PointSize:
                WriteScalar(PointSizeOutput(), component(0));
                break;
            case ExportOutput::Layer:
                WriteIntScalar(LayerOutput(), component(0));
                break;
            case ExportOutput::ViewportIndex:
                WriteIntScalar(ViewportIndexOutput(), component(0));
                break;
            case ExportOutput::ClipDistance:
            case ExportOutput::CullDistance: {
                const u32 index = outputs[component_index].index;
                if (vertex_ != nullptr && vertex_->clip_distance_emulation) {
                    // The emulated varying is one vec4 at Location 0 (DistanceOutput): four clip
                    // distances and no cull builtin, which the host does not have either.
                    if (outputs[component_index].output == ExportOutput::CullDistance) {
                        return Fail("export_cull_emulation", "distance " + std::to_string(index));
                    }
                    if (index >= EmulatedClipDistanceCount) {
                        return Fail("export_clip_emulation", "distance " + std::to_string(index));
                    }
                }
                if (index >= MaxDistanceOutputs) {
                    return Fail("export_target", "distance index " + std::to_string(index));
                }
                WriteDistance(DistanceOutput(outputs[component_index].output ==
                                             ExportOutput::CullDistance),
                              index, component(0));
                break;
            }
            }
            // Every enabled component consumes its source VGPR even when the map drops the value.
            data += 1;
        }
        return true;
    }
    const bool compressed = (mem.flags & Ir::MemCompr) != 0;
    // BB_V2_EXPORT_F16_DIRECT: the guest packs V_CVT_PKRTZ_F16_F32 straight into the export
    // source; when the attachment is ABGR_FP16 the two source floats are the components, and
    // unpacking the guest's half pair only to have the driver convert the f32 back is wasted
    // VALU and live range. The unpack stays as the other arm of the format specialization.
    const auto pack_source = [&](u32 value_id, std::array<Sirit::Id, 2>& out) -> bool {
        if (!Game::V2ExportF16Direct()) {
            return false;
        }
        u32 id = value_id;
        for (u32 depth = 0; depth < 8; ++depth) {
            if (id == Ir::NoValue || id >= program_.values.size()) {
                return false;
            }
            const Ir::ValueInfo& info = program_.Value(id);
            if (info.kind != Ir::ValueKind::Inst || info.block == Ir::NoBlock) {
                return false;
            }
            const Ir::Inst& def = program_.blocks[info.block].insts[info.index];
            const auto def_args = program_.Args(def);
            if ((def.op == Ir::Op::Copy || def.op == Ir::Op::Bitcast) &&
                def_args.size() == 1) {
                id = def_args[0];
                continue;
            }
            if (def.op != Ir::Op::Pack2xF16 || def_args.size() < 2) {
                return false;
            }
            out[0] = AsF32(Value(def_args[0]));
            out[1] = AsF32(Value(def_args[1]));
            return true;
        }
        return false;
    };
    if (compressed && target >= 8) {
        // The gate refuses compressed exports outside the MRTs (slice.cpp); a module that still
        // has one writes the two components each pair names.
        Sirit::Id var{};
        if (target >= 32 && IsVertexOutput(stage_) && target - 32 < 32) {
            var = VertexOutput(target - 32);
        } else if (target == 12 && IsVertexOutput(stage_)) {
            var = PositionOutput();
        }
        if (var.value == 0) {
            return Fail("export_target", "compressed target " + std::to_string(target));
        }
        if ((mem.exp_en & 1) != 0) {
            const Sirit::Id pair = component(0);
            write(var, 0, UnpackHalf(pair, false));
            write(var, 1, UnpackHalf(pair, true));
            data += 1;
        }
        if ((mem.exp_en & 4) != 0) {
            const Sirit::Id pair = component(0);
            write(var, 2, UnpackHalf(pair, false));
            write(var, 3, UnpackHalf(pair, true));
        }
        return true;
    }
    if (target < 8) {
        if (stage_ != Stage::Fragment) {
            // Keep the reason the compressed branch gave before it moved out of the MRTs.
            if (compressed) {
                return Fail("export_target", "compressed target " + std::to_string(target));
            }
            return Fail("export_stage", "MRT in a vertex program");
        }
        const Sirit::Id var = MrtOutput(target);
        std::array<Sirit::Id, 4> components{ConstF32(0.0f), ConstF32(0.0f), ConstF32(0.0f),
                                            ConstF32(0.0f)};
        if (compressed) {
            // A compressed export writes whole 16-bit pairs: src0 is R,G and src1 is B,A. The
            // pair is unpacked by the target's export format (half, unorm or snorm) and the
            // colour buffer's swizzle orders the destinations, exactly as the old frontend's
            // ExportComponents path.
            if ((mem.exp_en & 1) != 0) {
                const Sirit::Id pair = component(0);
                std::array<Sirit::Id, 2> direct{};
                const bool direct_ok = pack_source(args[data], direct);
                components[0] = UnpackColor16(pair, false, target,
                                              direct_ok ? direct[0] : Sirit::Id{});
                components[1] = UnpackColor16(pair, true, target,
                                              direct_ok ? direct[1] : Sirit::Id{});
                data += 1;
            }
            if ((mem.exp_en & 4) != 0) {
                const Sirit::Id pair = component(0);
                std::array<Sirit::Id, 2> direct{};
                const bool direct_ok = pack_source(args[data], direct);
                components[2] = UnpackColor16(pair, false, target,
                                              direct_ok ? direct[0] : Sirit::Id{});
                components[3] = UnpackColor16(pair, true, target,
                                              direct_ok ? direct[1] : Sirit::Id{});
            }
        } else {
            for (u32 c = 0; c < 4; ++c) {
                if ((mem.exp_en & (1u << c)) != 0) {
                    // The exported VGPR is a dword; the MRT vector is float, and the swizzle
                    // selects whole components, so the bitcast must happen before the select.
                    components[c] = AsF32(component(0));
                    data += 1;
                }
            }
        }
        // Several EXP instructions can write one MRT: a component this instruction does not
        // export keeps the value the output had, so the whole vector is merged and stored once.
        const Sirit::Id loaded = module_.OpLoad(Vec(T(Basic::F32), 4), var);
        std::array<Sirit::Id, 4> present{};
        for (u32 source = 0; source < 4; ++source) {
            present[source] = SourcePresent(target, source, mem.exp_en, compressed);
        }
        std::array<Sirit::Id, 4> merged{};
        for (u32 dest = 0; dest < 4; ++dest) {
            const Sirit::Id previous =
                module_.OpCompositeExtract(T(Basic::F32), loaded, dest);
            const Sirit::Id swizzled = SwizzledComponent(components, target, dest);
            Sirit::Id writes = present[dest];
            const Sirit::Id selector =
                SpecConstantU32(Shader::AbiV2::ColorSwizzleSpecId(target, dest));
            for (u32 source = 0; source < 4; ++source) {
                // The source component the swizzle names decides whether this destination is
                // written (the format mask applies before the swizzle, as the old path does).
                const Sirit::Id match =
                    module_.OpIEqual(T(Basic::Bool), selector, ConstU32(4u + source));
                writes = module_.OpSelect(T(Basic::Bool), match, present[source], writes);
            }
            merged[dest] =
                module_.OpSelect(T(Basic::F32), writes, swizzled, previous);
        }
        module_.OpStore(var, module_.OpCompositeConstruct(
                                 Vec(T(Basic::F32), 4), std::span<const Sirit::Id>(merged)));
        return true;
    }
    if (target == 8) {
        if (stage_ != Stage::Fragment) {
            return Fail("export_stage", "depth outside a fragment program");
        }
        if ((mem.exp_en & 1) != 0) {
            const Sirit::Id var = DepthOutput();
            WriteScalar(var, component(0));
        }
        return true;
    }
    if (target == 12 && IsVertexOutput(stage_)) {
        const Sirit::Id var = PositionOutput();
        for (u32 c = 0; c < 4; ++c) {
            if ((mem.exp_en & (1u << c)) != 0) {
                write(var, c, component(0));
                data += 1;
            }
        }
        return true;
    }
    if (target >= 32 && IsVertexOutput(stage_)) {
        const u32 location = target - 32;
        if (location >= 32) {
            return Fail("export_param", std::to_string(target));
        }
        const Sirit::Id var = VertexOutput(location);
        if (var.value == 0) {
            return false;
        }
        for (u32 c = 0; c < 4; ++c) {
            if ((mem.exp_en & (1u << c)) != 0) {
                write(var, c, component(0));
                data += 1;
            }
        }
        return true;
    }
    return Fail("export_target", std::to_string(target));
}

bool Builder::EmitInterp(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    if (stage_ != Stage::Fragment) {
        return Fail("interp_stage", "VINTRP outside a fragment program");
    }
    if (fragment_ == nullptr) {
        return Fail("fragment_state", "VINTRP without the draw's SPI state");
    }
    if (mem.attr >= 32 || mem.chan >= 4) {
        return Fail("interp_attr", std::to_string(mem.attr));
    }
    if (mem.attr >= fragment_->num_inputs) {
        return Fail("interp_slot", std::to_string(mem.attr));
    }
    const FragmentInput& input = fragment_->inputs[mem.attr];
    // The host has barycentrics but no AMD explicit vertex parameters: the P1/P2 pair
    // interpolates from the per-vertex values by hand, as the old frontend's
    // needs_manual_interpolation does (frontend/translate/vector_interpolation.cpp). A default
    // slot, a flat slot and a passthrough MOV keep the host-interpolated or flat form below.
    const bool manual =
        fragment_->manual_interpolation && !input.is_default && !input.is_flat;
    if (mem.interp_mode == 2) {
        // V_INTERP_MOV_F32: selector 0 reads P10 and subtracts P0, 1 reads P20 and subtracts P0,
        // 2 reads P0 itself (vector_interpolation.cpp). A FLAT_SHADE slot has the same value at
        // every vertex, so the Flat input is every P and the select-0/1 delta is zero (emitted as
        // the same subtraction so an equal NaN pair keeps its old result). A non-FLAT_SHADE MOV
        // reads one vertex's value from the per-vertex array, or has no host input at all.
        if (input.is_default) {
            return Fail("interp_default_mov", std::to_string(mem.attr));
        }
        if (mem.interp_source > 2) {
            return Fail("interp_selector", std::to_string(mem.interp_source));
        }
        if (!input.is_flat && !manual) {
            return Fail("interp_pervertex", std::to_string(mem.attr));
        }
        Sirit::Id bits{};
        if (manual) {
            const Sirit::Id f32 = T(Basic::F32);
            Sirit::Id value = PerVertexInputF32(mem.attr, mem.chan,
                                                (mem.interp_source + 1u) % 3u);
            if (mem.interp_source != 2 && !input.is_passthrough) {
                value = module_.OpFSub(f32, value,
                                       PerVertexInputF32(mem.attr, mem.chan, 0u));
            }
            // NoteType before AsU32: the FSub is a fresh float id As cannot bitcast otherwise,
            // and the VGPR entry value is the raw bits of this float.
            bits = AsU32(NoteType(value, f32));
        } else {
            const Sirit::Id var =
                InterpInputVar(input.location, InterpPrimary::Flat, InterpAux::None);
            if (var.value == 0) {
                return false;
            }
            const Sirit::Id value = module_.OpLoad(Vec(T(Basic::F32), 4), var);
            Sirit::Id component = module_.OpCompositeExtract(T(Basic::F32), value, mem.chan);
            if (mem.interp_source != 2 && !input.is_passthrough) {
                component = module_.OpFSub(T(Basic::F32), component, component);
            }
            bits = module_.OpBitcast(T(Basic::U32), component);
        }
        SetValue(inst.result, bits, T(Basic::U32));
        return true;
    }
    if (mem.interp_mode == 0) {
        const auto args = program_.Args(inst);
        if (!manual) {
            // The host interpolates P2; the old translator's V_INTERP_P1_F32 returns without
            // writing VDST (vector_interpolation.cpp), so the destination keeps its previous
            // value.
            if (args.size() < 2) {
                return Fail("interp_args", "P1 without the previous destination");
            }
            // The destination keeps its previous bits; `Value` may be a natural F32 id, so
            // record an id whose SPIR-V type is the U32 the IR value is typed as.
            SetValue(inst.result, AsU32(Value(args[1])), T(Basic::U32));
            return true;
        }
        if (args.size() < 2) {
            return Fail("interp_args", "P1 without the previous destination");
        }
        // VDST = (P1 - P0) * I + P0, the old translator's manual V_INTERP_P1_F32.
        const Sirit::Id f32 = T(Basic::F32);
        const Sirit::Id p0 = PerVertexInputF32(mem.attr, mem.chan, 0u);
        const Sirit::Id p1 = PerVertexInputF32(mem.attr, mem.chan, 1u);
        const Sirit::Id i = AsF32(Value(args[0]));
        const Sirit::Id value =
            module_.OpFma(f32, module_.OpFSub(f32, p1, p0), i, p0);
        SetValue(inst.result, AsU32(NoteType(value, f32)), T(Basic::U32));
        return true;
    }
    Sirit::Id bits{};
    if (input.is_default) {
        // A slot the vertex shader does not write: P2 produces its DEFAULT_VALUE constant.
        const float value = FragmentDefaultInputValues[input.default_value][mem.chan];
        bits = ConstU32(std::bit_cast<u32>(value));
    } else if (input.is_flat) {
        // A flat slot read through the P2 form still takes the provoking vertex's value: the
        // host's Flat input is that value, whatever barycentric the instruction names.
        const Sirit::Id var = InterpInputVar(input.location, InterpPrimary::Flat, InterpAux::None);
        if (var.value == 0) {
            return false;
        }
        const Sirit::Id value = module_.OpLoad(Vec(T(Basic::F32), 4), var);
        bits = module_.OpBitcast(T(Basic::U32),
                                 module_.OpCompositeExtract(T(Basic::F32), value, mem.chan));
    } else if (manual) {
        // VDST = (P2 - P0) * J + VDST, accumulated into the P1 result the instruction carries.
        const auto args = program_.Args(inst);
        if (args.size() < 2) {
            return Fail("interp_args", "P2 without the accumulated destination");
        }
        const Sirit::Id f32 = T(Basic::F32);
        const Sirit::Id p0 = PerVertexInputF32(mem.attr, mem.chan, 0u);
        const Sirit::Id p2 = PerVertexInputF32(mem.attr, mem.chan, 2u);
        const Sirit::Id j = AsF32(Value(args[0]));
        const Sirit::Id accumulated = AsF32(Value(args[1]));
        const Sirit::Id value =
            module_.OpFma(f32, module_.OpFSub(f32, p2, p0), j, accumulated);
        bits = AsU32(NoteType(value, f32));
    } else {
        if (interp_qualifier_set_[mem.attr] == 0) {
            return Fail("interp_source", std::to_string(mem.interp_source));
        }
        const InterpQualifier qualifier = interp_qualifiers_[mem.attr];
        const Sirit::Id var = InterpInputVar(input.location, qualifier.primary, qualifier.aux);
        if (var.value == 0) {
            return false;
        }
        const Sirit::Id value = module_.OpLoad(Vec(T(Basic::F32), 4), var);
        bits = module_.OpBitcast(T(Basic::U32),
                                 module_.OpCompositeExtract(T(Basic::F32), value, mem.chan));
    }
    SetValue(inst.result, bits, T(Basic::U32));
    return true;
}

bool Builder::EmitMemory(const Ir::Block& block, const Ir::Inst& inst, const Ir::MemInfo& mem) {
    phase_ = "memory";
    if (mem.word != 0) {
        return true;
    }
    if (mem.kind == Ir::MemKind::ScalarLoad && !lazy_sharp_state_.empty()) {
        // BB_V2_READY_LAZY_SHARP: this load feeds one image's T#/S# operands and nothing else.
        // Its guest position is before that image, so leaving it out here lets the first use
        // (the image's hash-fallback arm) emit it; a draw with a CPU index never reads it.
        bool deferred = false;
        for (const u32 id : MemResults(inst.imm)) {
            if (id != Ir::NoValue && id < lazy_sharp_state_.size() &&
                lazy_sharp_state_[id] != 0 && value_ready_[id] == 0) {
                deferred = true;
                break;
            }
        }
        if (deferred) {
            return true;
        }
    }
    switch (mem.kind) {
    case Ir::MemKind::ScalarLoad:
        return EmitScalarLoad(inst, mem);
    case Ir::MemKind::BufferLoad:
        return EmitBufferLoad(inst, mem);
    case Ir::MemKind::BufferStore:
        return EmitBufferStore(inst, mem);
    case Ir::MemKind::ImageSample:
    case Ir::MemKind::ImageGather:
    case Ir::MemKind::ImageLoad:
    case Ir::MemKind::ImageStore:
    case Ir::MemKind::ImageQuery:
        return EmitImage(inst, mem);
    case Ir::MemKind::Export:
        return EmitExport(block, inst, mem);
    case Ir::MemKind::Interp:
        return EmitInterp(inst, mem);
    case Ir::MemKind::Swizzle:
        return EmitSwizzle(inst, mem);
    case Ir::MemKind::SharedLoad:
        return EmitShared(inst, mem);
    case Ir::MemKind::SharedStore:
        if (stage_ == Stage::Local) {
            return EmitLocalStore(inst, mem);
        }
        return EmitShared(inst, mem);
    case Ir::MemKind::ImageAtomic:
        return EmitImageAtomic(inst, mem);
    case Ir::MemKind::BufferAtomic:
        return EmitBufferAtomic(inst, mem);
    case Ir::MemKind::SharedAtomic:
        return EmitSharedAtomic(inst, mem);
    case Ir::MemKind::DataAppend:
        return EmitDataAppend(inst, mem);
    case Ir::MemKind::DataConsume:
        return EmitDataConsume(inst, mem);
    case Ir::MemKind::CacheOp:
        return true;
    default:
        (void)block;
        return Fail("memory_kind", Ir::OpName(inst.op));
    }
}

} // namespace GcnV2::Spirv
