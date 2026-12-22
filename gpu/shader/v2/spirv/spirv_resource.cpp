// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 5: resource declarations. The temporary ABI v2 layout is set 0 and
// binding = plan slot for every buffer, image and sampler. SGPR entry values come from a
// storage buffer at the reserved binding 65535; it is not a plan resource and only stands in for
// the draw-time user-data record until step 6 writes the real table.
#include "shader/abi_v2/bindings.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::BufferStruct() {
    if (buffer_struct_.value != 0) {
        return buffer_struct_;
    }
    const Sirit::Id element = T(Basic::U32);
    const Sirit::Id array = module_.TypeRuntimeArray(element);
    module_.Decorate(array, spv::Decoration::ArrayStride, 4u);
    buffer_struct_ = module_.TypeStruct(std::span<const Sirit::Id>({array}));
    module_.Decorate(buffer_struct_, spv::Decoration::Block);
    module_.MemberDecorate(buffer_struct_, 0u, spv::Decoration::Offset, 0u);
    return buffer_struct_;
}

Sirit::Id Builder::BufferElementStruct(u32 bytes) {
    Sirit::Id& cached = bytes == 1 ? buffer_byte_struct_ : buffer_half_struct_;
    if (cached.value != 0) {
        return cached;
    }
    // Same binding, element width of the store: a byte store must write one byte, not a dword
    // read-modify-write (the lanes of one wave address the four bytes of a dword independently,
    // and a plain load/store pair loses their stores; the old backend writes through this view).
    const Sirit::Id element = T(bytes == 1 ? Basic::U8 : Basic::U16);
    // An 8/16-bit view of a storage buffer needs the storage capability on top of Int8/Int16
    // (the old backend's DefineBuffer declares the same pair for every module).
    module_.AddCapability(bytes == 1 ? spv::Capability::StorageBuffer8BitAccess
                                     : spv::Capability::StorageBuffer16BitAccess);
    module_.AddExtension(bytes == 1 ? "SPV_KHR_8bit_storage" : "SPV_KHR_16bit_storage");
    const Sirit::Id array = module_.TypeRuntimeArray(element);
    module_.Decorate(array, spv::Decoration::ArrayStride, bytes);
    cached = module_.TypeStruct(std::span<const Sirit::Id>({array}));
    module_.Decorate(cached, spv::Decoration::Block);
    module_.MemberDecorate(cached, 0u, spv::Decoration::Offset, 0u);
    return cached;
}

Sirit::Id Builder::BufferElementVar(u32 slot, u32 bytes) {
    std::vector<Sirit::Id>& vars = bytes == 1 ? buffer_byte_vars_ : buffer_half_vars_;
    if (slot >= vars.size()) {
        return {};
    }
    if (vars[slot].value != 0) {
        return vars[slot];
    }
    const Sirit::Id block = BufferElementStruct(bytes);
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, "resource_" + std::to_string(slot) + (bytes == 1 ? "_u8" : "_u16"));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::ResourceBinding(stage_ == Stage::Vertex, slot));
    vars[slot] = var;
    return var;
}

Sirit::Id Builder::ConstantVar(u32 root) {
    const u32 key = root == 0xFFFFFFFFu ? 256u : root;
    if (const auto it = constant_vars_.find(key); it != constant_vars_.end()) {
        return it->second;
    }
    const Sirit::Id block = BufferStruct();
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, "constant_table_" + std::to_string(key));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::ConstantTableBinding(stage_ == Stage::Vertex, key));
    constant_vars_.emplace(key, var);
    return var;
}

u32 Builder::ConstantRoot(u32 value) {
    for (u32 guard = 0; guard < 32 && value != Ir::NoValue; ++guard) {
        if (value >= program_.values.size()) {
            break;
        }
        const Ir::ValueInfo& info = program_.Value(value);
        if (info.kind == Ir::ValueKind::Entry) {
            if (info.var != Ir::NoVar && Ir::VariableOf(info.var).kind == Ir::VarKind::Sgpr) {
                return Ir::VariableOf(info.var).index;
            }
            break;
        }
        if (info.kind != Ir::ValueKind::Inst || info.block == Ir::NoBlock) {
            break;
        }
        const Ir::Inst& inst = program_.blocks[info.block].insts[info.index];
        if (inst.op != Ir::Op::Make64 && inst.op != Ir::Op::Copy &&
            inst.op != Ir::Op::Bitcast && inst.op != Ir::Op::Lo32) {
            break;
        }
        if (inst.args.empty()) {
            break;
        }
        value = inst.args[0];
    }
    return 0xFFFFFFFFu;
}

Sirit::Id Builder::FallbackBuffer(u32 root) {
    const u32 key = root == 0xFFFFFFFFu ? 256u : root;
    if (const auto it = fallback_buffers_.find(key); it != fallback_buffers_.end()) {
        return it->second;
    }
    const Sirit::Id block = BufferStruct();
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, "dynamic_buffer_" + std::to_string(key));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding, 32768u + key);
    fallback_buffers_.emplace(key, var);
    return var;
}

Sirit::Id Builder::FallbackImage(u32 root) {
    const u32 key = root == 0xFFFFFFFFu ? 256u : root;
    if (const auto it = fallback_images_.find(key); it != fallback_images_.end()) {
        return it->second;
    }
    // Depth = 1 keeps the dummy usable for both ordinary sampling and the Dref forms, which
    // require a depth image type. EmitImage must declare the loaded type identically.
    const Sirit::Id image_type = module_.TypeImage(
        T(Basic::F32), spv::Dim::Dim2D, 1, false, false, 1, spv::ImageFormat::Unknown);
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, image_type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "dynamic_image_" + std::to_string(key));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding, 33024u + key);
    fallback_images_.emplace(key, var);
    return var;
}

Sirit::Id Builder::FallbackSampler(u32 root) {
    const u32 key = root == 0xFFFFFFFFu ? 256u : root;
    if (const auto it = fallback_samplers_.find(key); it != fallback_samplers_.end()) {
        return it->second;
    }
    const Sirit::Id sampler_type = module_.TypeSampler();
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, sampler_type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "dynamic_sampler_" + std::to_string(key));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding, 33280u + key);
    fallback_samplers_.emplace(key, var);
    return var;
}

u32 Builder::DescriptorRoot(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg >= inst.args.size()) {
        return 0xFFFFFFFFu;
    }
    return ConstantRoot(inst.args[mem.resource_arg]);
}

Sirit::Id Builder::BufferForMem(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot != Plan::NoSlot) {
        return BufferVar(slot);
    }
    return FallbackBuffer(DescriptorRoot(inst, mem));
}

Sirit::Id Builder::BufferVar(u32 slot) {
    if (slot >= buffer_vars_.size()) {
        return {};
    }
    if (buffer_vars_[slot].value != 0) {
        return buffer_vars_[slot];
    }
    const Sirit::Id block = BufferStruct();
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, "resource_" + std::to_string(slot));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::ResourceBinding(stage_ == Stage::Vertex, slot));
    buffer_vars_[slot] = var;
    return var;
}

Sirit::Id Builder::UserDataVar() {
    if (user_data_var_.value != 0) {
        return user_data_var_;
    }
    user_data_struct_ = BufferStruct();
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, user_data_struct_);
    user_data_var_ = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(user_data_var_, "user_data");
    module_.Decorate(user_data_var_, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(user_data_var_, spv::Decoration::Binding, user_data_binding_);
    return user_data_var_;
}

Sirit::Id Builder::BufferForMemElements(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                        u32 bytes) {
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot != Plan::NoSlot) {
        return BufferElementVar(slot, bytes);
    }
    const u32 key = DescriptorRoot(inst, mem);
    std::unordered_map<u32, Sirit::Id>& aliases =
        bytes == 1 ? fallback_byte_buffers_ : fallback_half_buffers_;
    const auto it = aliases.find(key);
    if (it != aliases.end()) {
        return it->second;
    }
    const Sirit::Id block = BufferElementStruct(bytes);
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, std::string(bytes == 1 ? "dynamic_byte_" : "dynamic_half_") +
                          std::to_string(key));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding, 32768u + key);
    aliases.emplace(key, var);
    return var;
}

Sirit::Id Builder::ImageType(const Plan::Resource& resource) {
    const bool storage = (resource.usage & Plan::UsageStore) != 0 &&
                         (resource.usage & (Plan::UsageSample | Plan::UsageGather |
                                            Plan::UsageLoad)) == 0;
    const bool arrayed = (resource.usage & Plan::UsageArray) != 0;
    // A compare (PCF) sample uses OpImage*Dref*, which requires a depth image. Depth = 1 also
    // permits ordinary sampling of the same image, so one descriptor still serves both uses.
    const u32 depth = !storage && (resource.usage & Plan::UsageCompare) != 0 ? 1u : 0u;
    return module_.TypeImage(T(Basic::F32), spv::Dim::Dim2D, depth, arrayed, false,
                             storage ? 2 : 1,
                             // A storage image is declared format-less: the guest T# format is
                             // per dispatch and the binder's view carries it (as the old
                             // backend's ImageFormat::Unknown for non-atomic storage images).
                             spv::ImageFormat::Unknown);
}

Sirit::Id Builder::ImageVar(u32 slot) {
    if (slot >= image_vars_.size()) {
        return {};
    }
    if (image_vars_[slot].value != 0) {
        return image_vars_[slot];
    }
    const Plan::Resource& resource = plan_.resources[slot];
    const Sirit::Id image_type = ImageType(resource);
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, image_type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "image_" + std::to_string(slot));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::ResourceBinding(stage_ == Stage::Vertex, slot));
    image_vars_[slot] = var;
    image_storage_[slot] =
        (resource.usage & Plan::UsageStore) != 0 &&
                (resource.usage & (Plan::UsageSample | Plan::UsageGather | Plan::UsageLoad)) == 0
            ? 1
            : 0;
    return var;
}

Sirit::Id Builder::SamplerVar(u32 slot) {
    if (slot >= sampler_vars_.size()) {
        return {};
    }
    if (sampler_vars_[slot].value != 0) {
        return sampler_vars_[slot];
    }
    const Sirit::Id sampler_type = module_.TypeSampler();
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, sampler_type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "sampler_" + std::to_string(slot));
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::ResourceBinding(stage_ == Stage::Vertex, slot));
    sampler_vars_[slot] = var;
    return var;
}

bool Builder::DeclareResources() {
    buffer_vars_.assign(plan_.resources.size(), {});
    buffer_byte_vars_.assign(plan_.resources.size(), {});
    buffer_half_vars_.assign(plan_.resources.size(), {});
    image_vars_.assign(plan_.resources.size(), {});
    sampler_vars_.assign(plan_.resources.size(), {});
    image_storage_.assign(plan_.resources.size(), 0);
    return true;
}

} // namespace GcnV2::Spirv
