// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 5: typed memory, EXP and VINTRP. Buffers are storage buffers at
// their plan slot; the V# base is the binding base, so the shader address is the GCN in-buffer
// offset (element offset, voffset, soffset and index*stride). Images use a separate sampled image
// and sampler variable per plan slot, as the plan keeps them separate.
#include <algorithm>
#include <array>
#include <bit>
#include <string_view>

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
    if (inst.op == Ir::Op::IAdd || inst.op == Ir::Op::ISub || inst.op == Ir::Op::IMul ||
        inst.op == Ir::Op::And || inst.op == Ir::Op::Or || inst.op == Ir::Op::Shl) {
        // The IR keeps the machine instruction's arithmetic: shift counts like `7 & 0x1f` and
        // the masks a program computes are ordinary And/Or/Shl nodes, not literals, and a patch
        // slot is reached with IMul/IAdd. Folding them here is exact; without it a local
        // stage's address looks dynamic and the patch offset cannot be recovered.
        if (inst.args.size() < 2) {
            return false;
        }
        u32 left = 0;
        u32 right = 0;
        if (!ConstantBits(program, inst.args[0], left, depth + 1, patch_base_zero) ||
            !ConstantBits(program, inst.args[1], right, depth + 1, patch_base_zero)) {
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
    if ((inst.op != Ir::Op::Copy && inst.op != Ir::Op::Bitcast) || inst.args.empty()) {
        return false;
    }
    return ConstantBits(program, inst.args[0], bits, depth + 1, patch_base_zero);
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
    return module_.OpShiftRightLogical(T(Basic::U32), dword, ConstU32(16));
}

Sirit::Id Builder::BufferAddress(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    Sirit::Id address = ConstU32(mem.offset);
    const auto add = [&](Sirit::Id value) { address = AddU32(address, AsU32(value)); };
    if (mem.soffset_arg != Ir::NoArg) {
        add(Value(inst.args[mem.soffset_arg]));
    }
    if ((mem.flags & Ir::MemOffen) != 0 && mem.address_arg != Ir::NoArg) {
        add(Value(inst.args[mem.address_arg]));
    }
    if ((mem.flags & Ir::MemAddr64) != 0 && mem.address_arg != Ir::NoArg) {
        add(module_.OpUConvert(T(Basic::U32), AsU64(Value(inst.args[mem.address_arg]))));
    }
    if ((mem.flags & Ir::MemIdxen) != 0 && mem.index_arg != Ir::NoArg) {
        const Sirit::Id index = AsU32(Value(inst.args[mem.index_arg]));
        const u32 slot = plan_.node_slots[inst.imm];
        const Sirit::Id stride = BufferStride(slot);
        add(MulU32(index, stride));
    }
    if (mem.offset_arg != Ir::NoArg) {
        add(Value(inst.args[mem.offset_arg]));
    }
    if (const Sirit::Id offset = NodeBufferOffset(inst); offset.value != 0) {
        add(offset);
    }
    return address;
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
        return BufferOffset(slot);
    }
    return {};
}

Sirit::Id Builder::LoadWord(const Ir::Inst& inst, const Ir::MemInfo& mem,
                            Sirit::Id byte_address) {
    const u32 slot = plan_.node_slots[inst.imm];
    Sirit::Id buffer{};
    if (slot != Plan::NoSlot) {
        buffer = BufferVar(slot);
    } else if (mem.kind == Ir::MemKind::ScalarLoad && mem.resource_arg == Ir::NoArg) {
        // An untraced constant table still has a user-data pointer; the temporary ABI binds it
        // at 16384 + root so a runtime table offset can be read. Not a plan slot.
        const u32 address =
            mem.address_arg != Ir::NoArg && mem.address_arg < inst.args.size()
                ? inst.args[mem.address_arg]
                : Ir::NoValue;
        buffer = ConstantVar(ConstantRoot(address));
    } else {
        buffer = BufferForMem(inst, mem);
    }
    if (buffer.value == 0) {
        return {};
    }
    // A translation-time address (the instruction's immediate offset, a constant soffset, the
    // binding's fixed remainder) is a constant index, as the old backend's: an expression the
    // driver only later folds leaves every chain looking dynamic and blocks vector loads.
    const Sirit::Id word_address = AsU32(byte_address);
    u32 address_bits = 0;
    const Sirit::Id index = WordConstant(word_address, address_bits) && address_bits % 4 == 0
                                ? ConstU32(address_bits / 4)
                                : module_.OpShiftRightLogical(T(Basic::U32), word_address,
                                                              ConstU32(2));
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);
    (void)mem;
    return NoteType(module_.OpLoad(T(Basic::U32), pointer), T(Basic::U32));
}

bool Builder::EmitScalarLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    Sirit::Id address = ConstU32(mem.offset);
    if (mem.offset_arg != Ir::NoArg) {
        address = AddU32(address, AsU32(Value(inst.args[mem.offset_arg])));
    }
    // An S_LOAD through a traced read V# reads the same descriptor as a vector load, so it needs
    // the same sub-alignment bytes; the constant-table fallback binds at its own start (zero).
    if (const Sirit::Id offset = NodeBufferOffset(inst); offset.value != 0) {
        address = AddU32(address, offset);
    }
    const std::vector<u32> results = MemResults(inst.imm);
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
    // A formatted access is still a typed read of the buffer the V# names; the ES/GS ring
    // lowerings match the untyped BufferLoad/Store the old frontend's RingAccessElimination
    // also matches, so the format wins when both flags are present.
    if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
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
        // The storage buffer is an array of dwords. Load the containing dword and extract the
        // addressed byte/halfword, then zero- or sign-extend it to the GCN result dword.
        const Sirit::Id word_address =
            module_.OpBitwiseAnd(T(Basic::U32), address, ConstU32(~3u));
        const Sirit::Id raw = LoadWord(inst, mem, word_address);
        const Sirit::Id shift = module_.OpIMul(
            T(Basic::U32),
            module_.OpBitwiseAnd(T(Basic::U32), address, ConstU32(3u)), ConstU32(8));
        const u32 bits = u32(mem.size) * 8;
        Sirit::Id value{};
        if ((mem.flags & Ir::MemSigned) != 0) {
            value = module_.OpBitcast(
                T(Basic::U32),
                module_.OpBitFieldSExtract(T(Basic::I32), AsI32(raw), shift, ConstU32(bits)));
        } else {
            value = module_.OpBitFieldUExtract(T(Basic::U32), raw, shift, ConstU32(bits));
        }
        if (!results.empty() && results[0] != Ir::NoValue) {
            SetValue(results[0], value, T(Basic::U32));
        }
        return true;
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
    if (stage_ == Stage::Hull && mem.soffset_arg != Ir::NoArg &&
        TessFactorBuffer(inst.args[mem.soffset_arg])) {
        return EmitHullFactorStore(inst, mem);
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
            mem.data_arg >= inst.args.size()) {
            return Fail("buffer_store_size", std::to_string(mem.size));
        }
        StoreSubDword(inst, mem, address, mem.size, Value(inst.args[mem.data_arg]));
        return true;
    }
    const Sirit::Id buffer = BufferForMem(inst, mem);
    Sirit::Id merge{};
    if (!BeginExecGuard(inst, mem, merge)) {
        return false;
    }
    for (u32 word = 0; word < mem.data_words; ++word) {
        const Sirit::Id offset = word == 0 ? address : AddU32(address, ConstU32(word * 4));
        u32 address_bits = 0;
        const Sirit::Id index = WordConstant(offset, address_bits) && address_bits % 4 == 0
                                    ? ConstU32(address_bits / 4)
                                    : module_.OpShiftRightLogical(T(Basic::U32), offset,
                                                                  ConstU32(2));
        const Sirit::Id pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);
        module_.OpStore(pointer, AsU32(Value(inst.args[mem.data_arg + word])));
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
    for (u32 word = 0; word < mem.data_words; ++word) {
        const u32 offset = mem.offset + word * 4;
        if (offset % 4 != 0) {
            return Fail("export_target", "ES ring offset " + std::to_string(offset));
        }
        const Sirit::Id value = Value(inst.args[mem.data_arg + word]);
        if (offset < 16) {
            WriteComponent(PositionOutput(), offset / 4, value);
            continue;
        }
        const u32 location = offset / 16 - 1;
        if (location >= 32) {
            return Fail("export_target", "ES ring parameter " + std::to_string(location));
        }
        WriteComponent(VertexOutput(location), (offset / 4) % 4, value);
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
    u32 soffset = 0;
    if (mem.soffset_arg == Ir::NoArg ||
        !ConstantBits(program_, inst.args[mem.soffset_arg], soffset)) {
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
    if (vertex_arg == Ir::NoArg || vertex_arg >= inst.args.size()) {
        return Fail("geometry_ring", "ring load without a vertex index");
    }
    const Sirit::Id vertex = module_.OpShiftRightLogical(
        T(Basic::U32), AsU32(Value(inst.args[vertex_arg])), ConstU32(2));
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
        const Sirit::Id value = Value(inst.args[mem.data_arg + word]);
        if (output->position) {
            WriteComponent(PositionOutput(), output->component, value);
        } else {
            WriteComponent(VertexOutput(output->location), output->component, value);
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
    u32 address = 0;
    const u32 address_value =
        mem.address_arg != Ir::NoArg ? inst.args[mem.address_arg] : Ir::NoValue;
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
        if (data + element_words > inst.args.size()) {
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
            WriteComponent(VertexOutput(location), (component / 4) % 4,
                           Value(inst.args[data + word]));
        }
        data += element_words;
    }
    return true;
}

Sirit::Id Builder::ImageCoordinate(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                                   bool integer, u32 base) {
    const u32 count = arrayed ? 3 : 2;
    std::vector<Sirit::Id> components;
    components.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        const Sirit::Id raw = Value(inst.args[mem.address_arg + base + i]);
        if (integer) {
            // OpImageFetch/OpImageWrite take integer coordinates. The vaddr already holds
            // integers; do not reinterpret or convert those bits to float.
            components.push_back(AsI32(raw));
        } else if (arrayed && i == 2) {
            // A 2D array slice is an integer in GCN, but the sample coordinate vector is float.
            components.push_back(module_.OpConvertSToF(T(Basic::F32), AsI32(raw)));
        } else {
            components.push_back(AsF32(raw));
        }
    }
    return module_.OpCompositeConstruct(Vec(integer ? T(Basic::I32) : T(Basic::F32), count),
                                        components);
}

Sirit::Id Builder::LodValue(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed) {
    if ((mem.image_mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0) {
        // IMAGE_SAMPLE_LZ has no LOD operand: sample level zero.
        return ConstF32(0.0f);
    }
    const u32 index = mem.address_arg + ImageModifierWords(mem.image_mods) +
                      (arrayed ? 3 : 2);
    return AsF32(Value(inst.args[index]));
}

Sirit::Id Builder::UnpackHalf(Sirit::Id bits, bool high) {
    Sirit::Id value = AsU32(bits);
    if (high) {
        value = module_.OpShiftRightLogical(T(Basic::U32), value, ConstU32(16));
    }
    const Sirit::Id low = module_.OpUConvert(T(Basic::U16), value);
    return module_.OpFConvert(T(Basic::F32), module_.OpBitcast(T(Basic::F16), low));
}

Sirit::Id Builder::UnpackColor16(Sirit::Id bits, bool high, u32 mrt) {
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
    return result;
}

bool Builder::EmitImage(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const u32 slot = plan_.node_slots[inst.imm];
    const bool fallback = slot == Plan::NoSlot || slot >= plan_.resources.size();
    if (fallback && mem.kind == Ir::MemKind::ImageStore) {
        return Fail("dynamic_resource", "storage image");
    }
    const Plan::Resource* resource = fallback ? nullptr : &plan_.resources[slot];
    const bool arrayed = fallback ? (mem.flags & Ir::MemDa) != 0
                                  : (resource->usage & Plan::UsageArray) != 0;
    const u32 mods = mem.image_mods;
    const u32 modifier_words = ImageModifierWords(mods);
    const bool has_offset = (mods & MimgBit(GcnV2::MimgModifier::Offset)) != 0;
    const bool has_bias = (mods & MimgBit(GcnV2::MimgModifier::LodBias)) != 0;
    const bool has_pcf = (mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0;
    const bool has_deriv = (mods & MimgBit(GcnV2::MimgModifier::Derivative)) != 0;
    const bool level0 = (mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0;
    const bool lod_operand = (mods & MimgBit(GcnV2::MimgModifier::Lod)) != 0;
    const bool fragment = stage_ == Stage::Fragment;
    const bool integer_coordinate =
        mem.kind == Ir::MemKind::ImageLoad || mem.kind == Ir::MemKind::ImageStore;
    // Loads and stores have no modifier block; samples and gathers put it before the coordinates.
    const u32 coordinate_base = integer_coordinate ? 0 : modifier_words;
    const Sirit::Id coordinate =
        ImageCoordinate(inst, mem, arrayed, integer_coordinate, coordinate_base);
    const Sirit::Id image_type =
        fallback ? module_.TypeImage(T(Basic::F32), spv::Dim::Dim2D, 1, false, false, 1,
                                     spv::ImageFormat::Unknown)
                 : ImageType(*resource);
    const Sirit::Id image =
        module_.OpLoad(image_type, fallback ? FallbackImage(DescriptorRoot(inst, mem))
                                            : ImageVar(slot));
    const u32 offset_index = 0;
    const u32 bias_index = has_offset ? 1u : 0u;
    const u32 compare_index = (has_offset ? 1u : 0u) + (has_bias ? 1u : 0u);
    const u32 derivative_index = compare_index + (has_pcf ? 1u : 0u);
    const auto argument = [&](u32 index) { return Value(inst.args[mem.address_arg + index]); };
    const auto extract_dmask = [&](Sirit::Id vec) {
        const std::vector<u32> results = MemResults(inst.imm);
        u32 word = 0;
        for (u32 component = 0; component < 4; ++component) {
            if ((mem.dmask & (1u << component)) == 0) {
                continue;
            }
            const Sirit::Id scalar = module_.OpCompositeExtract(T(Basic::F32), vec, component);
            if (word < results.size() && results[word] != Ir::NoValue) {
                SetValue(results[word], module_.OpBitcast(T(Basic::U32), scalar), T(Basic::U32));
            }
            ++word;
        }
    };
    // The GCN offset word packs three signed 6-bit fields (x [5:0], y [13:8], z [21:16]).
    const auto offset_value = [&](bool constant_only) -> Sirit::Id {
        if (mem.address_arg + offset_index >= inst.args.size()) {
            Fail("image_offset", "offset operand is missing");
            return {};
        }
        const u32 word = inst.args[mem.address_arg + offset_index];
        u32 bits = 0;
        if (ConstantBits(program_, word, bits)) {
            // The offset has the spatial dimensions only: a 2-D array sample takes vec3
            // coordinates but a 2-component offset.
            constexpr u32 offset_components = 2;
            std::vector<Sirit::Id> fields;
            fields.reserve(offset_components);
            for (u32 i = 0; i < offset_components; ++i) {
                const s32 field = s32((bits >> (i * 8)) & 0x3Fu);
                const s32 sign_extended = field >= 32 ? field - 64 : field;
                fields.push_back(ConstInt(T(Basic::I32), u32(sign_extended)));
            }
            // ConstOffset must be a constant object: OpCompositeConstruct of constants is
            // not constant, so use OpConstantComposite for the packed-field vector.
            return module_.ConstantComposite(Vec(T(Basic::I32), offset_components), fields);
        }
        if (constant_only) {
            // SPIR-V allows only ConstOffset on OpImageSample*; a runtime packed offset has
            // no valid operand there (Offset is restricted to gathers).
            Fail("image_modifier", "offset-dynamic");
            return {};
        }
        const Sirit::Id packed = AsU32(argument(offset_index));
        const auto field = [&](u32 bit) {
            Sirit::Id value = module_.OpShiftRightLogical(T(Basic::U32), packed, ConstU32(bit));
            value = module_.OpBitwiseAnd(T(Basic::U32), value, ConstU32(0x3Fu));
            value = module_.OpShiftLeftLogical(T(Basic::U32), value, ConstU32(26));
            return module_.OpShiftRightArithmetic(T(Basic::I32), AsI32(value), ConstU32(26));
        };
        constexpr u32 offset_components = 2;
        std::vector<Sirit::Id> fields;
        fields.reserve(offset_components);
        for (u32 i = 0; i < offset_components; ++i) {
            fields.push_back(field(i * 8));
        }
        return module_.OpCompositeConstruct(Vec(T(Basic::I32), offset_components), fields);
    };
    if (mem.kind == Ir::MemKind::ImageQuery) {
        // OpImageQuerySizeLod/OpImageQueryLevels/OpImageQueryLod all declare the ImageQuery
        // capability (the query opcodes are not available with Shader alone).
        module_.AddCapability(spv::Capability::ImageQuery);
        const std::string_view name =
            mem.name < program_.mem_names.size()
                ? std::string_view(program_.mem_names[mem.name])
                : std::string_view("?");
        const std::vector<u32> results = MemResults(inst.imm);
        const auto store = [&](u32 word, Sirit::Id value) {
            if (word < results.size() && results[word] != Ir::NoValue) {
                SetValue(results[word], NoteType(value, T(Basic::U32)), T(Basic::U32));
            }
        };
        if (name.starts_with("IMAGE_GET_RESINFO")) {
            const Sirit::Id lod = AsU32(argument(0));
            const Sirit::Id size = module_.OpImageQuerySizeLod(
                Vec(T(Basic::U32), arrayed ? 3 : 2), image, lod);
            const Sirit::Id levels = module_.OpImageQueryLevels(T(Basic::U32), image);
            const std::array<Sirit::Id, 4> components{
                module_.OpCompositeExtract(T(Basic::U32), size, 0),
                module_.OpCompositeExtract(T(Basic::U32), size, 1),
                arrayed ? module_.OpCompositeExtract(T(Basic::U32), size, 2) : ConstU32(0),
                levels};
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
        const u32 sampler_slot = plan_.node_sampler_slots[inst.imm];
        Sirit::Id sampler_var{};
        if (sampler_slot == Plan::NoSlot) {
            const u32 sampler_root =
                mem.sampler_arg != Ir::NoArg && mem.sampler_arg < inst.args.size()
                    ? ConstantRoot(inst.args[mem.sampler_arg])
                    : 0xFFFFFFFFu;
            sampler_var = FallbackSampler(sampler_root);
        } else {
            sampler_var = SamplerVar(sampler_slot);
        }
        const Sirit::Id sampler = module_.OpLoad(module_.TypeSampler(), sampler_var);
        const Sirit::Id sampled = module_.OpSampledImage(
            module_.TypeSampledImage(image_type), image, sampler);
        const Sirit::Id coordinate = ImageCoordinate(inst, mem, arrayed, false, 0);
        const Sirit::Id lod = module_.OpImageQueryLod(Vec(T(Basic::F32), 2), sampled, coordinate);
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

    Sirit::Id result{};
    if (mem.kind == Ir::MemKind::ImageSample || mem.kind == Ir::MemKind::ImageGather) {
        const u32 sampler_slot = plan_.node_sampler_slots[inst.imm];
        Sirit::Id sampler_var{};
        if (sampler_slot == Plan::NoSlot) {
            const u32 sampler_root =
                mem.sampler_arg != Ir::NoArg && mem.sampler_arg < inst.args.size()
                    ? ConstantRoot(inst.args[mem.sampler_arg])
                    : 0xFFFFFFFFu;
            sampler_var = FallbackSampler(sampler_root);
        } else {
            // A dynamic image keeps its full fallback descriptor, but a traced S# must still be
            // the one bound: using FallbackSampler here would silently change sampler state.
            sampler_var = SamplerVar(sampler_slot);
        }
        const Sirit::Id sampler = module_.OpLoad(module_.TypeSampler(), sampler_var);
        const Sirit::Id sampled = module_.OpSampledImage(
            module_.TypeSampledImage(image_type), image, sampler);
        // The operand order is the bit order of the ImageOperands mask: Bias, Lod, Grad,
        // ConstOffset/Offset. The GCN VADDR order is different; arguments are read below
        // through the explicit indexes, not through the position in this list.
        spv::ImageOperandsMask mask = spv::ImageOperandsMask::MaskNone;
        std::vector<Sirit::Id> operands;
        const auto add = [&](spv::ImageOperandsMask operand_mask, Sirit::Id value) {
            mask = static_cast<spv::ImageOperandsMask>(
                static_cast<u32>(mask) | static_cast<u32>(operand_mask));
            operands.push_back(value);
        };
        Sirit::Id offset{};
        if (has_offset) {
            offset = offset_value(mem.kind == Ir::MemKind::ImageSample);
            if (offset.value == 0) {
                return false;
            }
        }
        if (mem.kind == Ir::MemKind::ImageGather) {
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
                const u32 dimensions = arrayed ? 3 : 2;
                const Sirit::Id size = module_.OpImageQuerySizeLod(
                    Vec(T(Basic::U32), dimensions), image, ConstU32(0));
                const Sirit::Id width = module_.OpConvertUToF(
                    T(Basic::F32), module_.OpCompositeExtract(T(Basic::U32), size, 0));
                const Sirit::Id height = module_.OpConvertUToF(
                    T(Basic::F32), module_.OpCompositeExtract(T(Basic::U32), size, 1));
                Sirit::Id t_x = module_.OpCompositeExtract(T(Basic::F32), coordinate, 0);
                Sirit::Id t_y = module_.OpCompositeExtract(T(Basic::F32), coordinate, 1);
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
                        T(Basic::F32),
                        module_.OpCompositeExtract(T(Basic::I32), offset, 0));
                    const Sirit::Id off_y = module_.OpConvertSToF(
                        T(Basic::F32),
                        module_.OpCompositeExtract(T(Basic::I32), offset, 1));
                    t_x = module_.OpFAdd(T(Basic::F32), t_x, off_x);
                    t_y = module_.OpFAdd(T(Basic::F32), t_y, off_y);
                }
                const Sirit::Id base_x = module_.OpFloor(T(Basic::F32), t_x);
                const Sirit::Id base_y = module_.OpFloor(T(Basic::F32), t_y);
                const Sirit::Id layer =
                    arrayed ? module_.OpCompositeExtract(T(Basic::F32), coordinate, 2)
                            : Sirit::Id{};
                const Sirit::Id dref = has_pcf ? AsF32(argument(compare_index))
                                               : Sirit::Id{};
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
                    if (arrayed) {
                        components.push_back(layer);
                    }
                    const Sirit::Id at = module_.OpCompositeConstruct(
                        Vec(T(Basic::F32), dimensions), components);
                    Sirit::Id value{};
                    if (has_pcf) {
                        value = module_.OpImageSampleDrefExplicitLod(
                            T(Basic::F32), sampled, at, dref,
                            spv::ImageOperandsMask::Lod, ConstF32(0.0f));
                    } else {
                        const Sirit::Id texels = module_.OpImageSampleExplicitLod(
                            Vec(T(Basic::F32), 4), sampled, at,
                            spv::ImageOperandsMask::Lod, ConstF32(0.0f));
                        value = module_.OpCompositeExtract(T(Basic::F32), texels, channel);
                    }
                    if (texel < results.size() && results[texel] != Ir::NoValue) {
                        SetValue(results[texel],
                                 module_.OpBitcast(T(Basic::U32), value), T(Basic::U32));
                    }
                }
                return true;
            }
            if (!fragment) {
                // A vertex program has no derivatives; the hardware samples level zero, but
                // OpImageGather would still need an explicit Lod operand. Not seen in the
                // corpus; refuse rather than emit a sample at an unknown level.
                return Fail("image_stage", "gather outside a fragment program");
            }
            if (has_offset) {
                add(spv::ImageOperandsMask::Offset, offset);
            }
            if (has_pcf) {
                const Sirit::Id dref = AsF32(argument(compare_index));
                result = has_offset
                             ? module_.OpImageDrefGather(Vec(T(Basic::F32), 4), sampled,
                                                         coordinate, dref, mask, operands)
                             : module_.OpImageDrefGather(Vec(T(Basic::F32), 4), sampled,
                                                         coordinate, dref);
            } else {
                result = has_offset
                             ? module_.OpImageGather(Vec(T(Basic::F32), 4), sampled, coordinate,
                                                     ConstU32(channel), mask, operands)
                             : module_.OpImageGather(Vec(T(Basic::F32), 4), sampled, coordinate,
                                                     ConstU32(channel));
            }
            // A gather returns four texels, not four channels: dmask (one bit) selects the
            // channel and the four result words are the four texels in order.
            const std::vector<u32> results = MemResults(inst.imm);
            for (u32 texel = 0; texel < 4; ++texel) {
                if (texel >= results.size() || results[texel] == Ir::NoValue) {
                    continue;
                }
                const Sirit::Id scalar =
                    module_.OpCompositeExtract(T(Basic::F32), result, texel);
                SetValue(results[texel], module_.OpBitcast(T(Basic::U32), scalar),
                         T(Basic::U32));
            }
            return true;
        }
        // Bias is an implicit-LOD operand; a vertex program has no implicit LOD.
        if (has_bias && !fragment) {
            return Fail("image_stage", "bias outside a fragment program");
        }
        const bool derivatives = has_deriv;
        if (has_bias) {
            add(spv::ImageOperandsMask::Bias, AsF32(argument(bias_index)));
        }
        if (lod_operand) {
            add(spv::ImageOperandsMask::Lod, LodValue(inst, mem, arrayed));
        } else if (!derivatives && (level0 || !fragment)) {
            // _LZ and an implicit vertex sample both read level zero.
            add(spv::ImageOperandsMask::Lod, ConstF32(0.0f));
        }
        if (derivatives) {
            // Derivative VGPRs are B32 in the IR; the Grad operand is a float vector.
            const Sirit::Id dx = module_.OpCompositeConstruct(
                Vec(T(Basic::F32), 2), AsF32(argument(derivative_index)),
                AsF32(argument(derivative_index + 1)));
            const Sirit::Id dy = module_.OpCompositeConstruct(
                Vec(T(Basic::F32), 2), AsF32(argument(derivative_index + 2)),
                AsF32(argument(derivative_index + 3)));
            // Grad carries two ids under one mask bit; the second does not set a bit again.
            add(spv::ImageOperandsMask::Grad, dx);
            operands.push_back(dy);
        }
        if (has_offset) {
            add(mem.kind == Ir::MemKind::ImageSample ? spv::ImageOperandsMask::ConstOffset
                                                     : spv::ImageOperandsMask::Offset,
                offset);
        }
        if (has_pcf) {
            const Sirit::Id compare = AsF32(argument(compare_index));
            const bool has_lod = (static_cast<u32>(mask) &
                                  static_cast<u32>(spv::ImageOperandsMask::Lod)) != 0;
            if (has_lod || derivatives) {
                result = module_.OpImageSampleDrefExplicitLod(
                    T(Basic::F32), sampled, coordinate, compare, mask, operands);
            } else {
                result = operands.empty()
                             ? module_.OpImageSampleDrefImplicitLod(T(Basic::F32), sampled,
                                                                    coordinate, compare)
                             : module_.OpImageSampleDrefImplicitLod(
                                   T(Basic::F32), sampled, coordinate, compare, mask, operands);
            }
            // The compare result is returned in R, G and B; alpha is one (the old frontend's
            // IMAGE_SAMPLE_C write-back).
            result = module_.OpCompositeConstruct(Vec(T(Basic::F32), 4), result, result, result,
                                                  ConstF32(1.0f));
        } else {
            const bool explicit_lod = (static_cast<u32>(mask) &
                                       static_cast<u32>(spv::ImageOperandsMask::Lod)) != 0;
            if (explicit_lod || derivatives) {
                result = module_.OpImageSampleExplicitLod(Vec(T(Basic::F32), 4), sampled,
                                                          coordinate, mask, operands);
            } else {
                result = operands.empty()
                             ? module_.OpImageSampleImplicitLod(Vec(T(Basic::F32), 4), sampled,
                                                                coordinate)
                             : module_.OpImageSampleImplicitLod(Vec(T(Basic::F32), 4), sampled,
                                                                coordinate, mask, operands);
            }
        }
        extract_dmask(result);
        return true;
    }
    if (mem.kind == Ir::MemKind::ImageLoad) {
        const bool explicit_load =
            (mods & MimgBit(GcnV2::MimgModifier::Lod)) != 0 ||
            (mods & MimgBit(GcnV2::MimgModifier::Level0)) != 0;
        const Sirit::Id lod = explicit_load
                                  ? module_.OpConvertFToU(T(Basic::U32),
                                                          LodValue(inst, mem, arrayed))
                                  : ConstU32(0);
        result = module_.OpImageFetch(Vec(T(Basic::F32), 4), image, coordinate,
                                      spv::ImageOperandsMask::Lod, lod);
        extract_dmask(result);
        return true;
    }
    if (mem.kind == Ir::MemKind::ImageStore) {
        std::vector<Sirit::Id> components;
        components.reserve(4);
        u32 word = 0;
        for (u32 component = 0; component < 4; ++component) {
            if ((mem.dmask & (1u << component)) != 0 && word < mem.data_words) {
                components.push_back(AsF32(Value(inst.args[mem.data_arg + word])));
                ++word;
            } else {
                components.push_back(ConstF32(0.0f));
            }
        }
        module_.OpImageWrite(image, coordinate,
                             module_.OpCompositeConstruct(Vec(T(Basic::F32), 4), components));
        return true;
    }
    return Fail("image_kind", "unsupported image operation");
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
    if (inst.args.empty()) {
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
    const Sirit::Id source = AsU32(Value(inst.args[0]));
    const Sirit::Id result = module_.OpGroupNonUniformShuffle(
        T(Basic::U32), ConstU32(3), source, index);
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
            module_.OpIAdd(T(Basic::U32), AsU32(Value(inst.args[mem.address_arg])),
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
        module_.OpIAdd(T(Basic::U32), AsU32(Value(inst.args[mem.address_arg])),
                       ConstU32(dual ? 0u : u32(mem.ds_offset)));
    const u32 lanes = dual ? 2 : 1;
    // DS_READ2/WRITE2 offsets are in elements; ST64 scales them by another 64.
    const u32 scale = bytes * (stride ? 64u : 1u);
    const std::vector<u32> results = MemResults(inst.imm);
    if (store) {
        const u32 lane_words = element_words;
        u32 data = mem.data_arg;
        for (u32 lane = 0; lane < lanes; ++lane) {
            const u32 offset = dual ? u32(lane == 0 ? mem.ds_offset0 : mem.ds_offset1) * scale
                                    : 0u;
            const Sirit::Id address =
                offset == 0 ? base : module_.OpIAdd(T(Basic::U32), base, ConstU32(offset));
            for (u32 word = 0; word < lane_words; ++word) {
                const u32 arg = data + word;
                if (arg >= inst.args.size() || word >= mem.data_words) {
                    break;
                }
                module_.OpStore(word_pointer(module_.OpIAdd(T(Basic::U32), address,
                                                             ConstU32(word * 4))),
                                AsU32(Value(inst.args[arg])));
            }
            data += lane_words;
        }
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
        if (mem.exec_arg == Ir::NoArg || mem.exec_arg >= inst.args.size()) {
            return Fail("export_vm", "missing EXEC mask");
        }
        module_.AddExtension("SPV_EXT_demote_to_helper_invocation");
        module_.AddCapability(spv::Capability::DemoteToHelperInvocation);
        const Sirit::Id exec = AsU64(Value(inst.args[mem.exec_arg]));
        const Sirit::Id lane = module_.OpUConvert(T(Basic::U64), SubgroupLane());
        const Sirit::Id bit = module_.OpBitwiseAnd(
            T(Basic::U64), module_.OpShiftRightLogical(T(Basic::U64), exec, lane), ConstU64(1));
        const Sirit::Id active = module_.OpINotEqual(T(Basic::Bool), bit, ConstU64(0));
        const Sirit::Id inactive_label{module_.OpLabel()};
        const Sirit::Id merge_label{module_.OpLabel()};
        module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(active, merge_label, inactive_label);
        module_.AddLabel(inactive_label);
        module_.OpDemoteToHelperInvocationEXT();
        module_.OpBranch(merge_label);
        module_.AddLabel(merge_label);
    }
    if (mem.exp_en == 0) {
        return true;
    }
    u32 data = mem.data_arg;
    const auto component = [&](u32 index) -> Sirit::Id {
        return Value(inst.args[data + index]);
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
                components[0] = UnpackColor16(pair, false, target);
                components[1] = UnpackColor16(pair, true, target);
                data += 1;
            }
            if ((mem.exp_en & 4) != 0) {
                const Sirit::Id pair = component(0);
                components[2] = UnpackColor16(pair, false, target);
                components[3] = UnpackColor16(pair, true, target);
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
    if (mem.interp_mode == 0) {
        // The host interpolates P2; the old translator's V_INTERP_P1_F32 returns without writing
        // VDST (vector_interpolation.cpp), so the destination keeps its previous value.
        if (inst.args.size() < 2) {
            return Fail("interp_args", "P1 without the previous destination");
        }
        SetValue(inst.result, Value(inst.args[1]), T(Basic::U32));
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
        const Sirit::Id value = module_.OpLoad(Vec(T(Basic::F32), 4), var);
        bits = module_.OpBitcast(T(Basic::U32),
                                 module_.OpCompositeExtract(T(Basic::F32), value, mem.chan));
    } else {
        if (interp_qualifier_set_[mem.attr] == 0) {
            return Fail("interp_source", std::to_string(mem.interp_source));
        }
        const InterpQualifier qualifier = interp_qualifiers_[mem.attr];
        const Sirit::Id var = InterpInputVar(input.location, qualifier.primary, qualifier.aux);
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
