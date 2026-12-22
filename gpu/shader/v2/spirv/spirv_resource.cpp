// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: resource declarations. The temporary ABI v2 layout is set 0 and
// binding = plan slot for every buffer, image and sampler. SGPR entry values come from a
// storage buffer at the reserved binding 65535; it is not a plan resource and only stands in for
// the draw-time user-data record until step 6 writes the real table.
#include "shader/abi_v2/bindings.h"
#include "shader/abi_v2/bindless.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

namespace {

[[nodiscard]] spv::ImageFormat DeclaredImageFormat(const ImageSpecialization* spec) noexcept {
    if (spec == nullptr) {
        return spv::ImageFormat::Unknown;
    }
    switch (spec->format) {
    case ImageFormatClass::R32Uint:
        return spv::ImageFormat::R32ui;
    case ImageFormatClass::R32Sint:
        return spv::ImageFormat::R32i;
    case ImageFormatClass::R32Float:
        return spv::ImageFormat::R32f;
    case ImageFormatClass::Unknown:
        break;
    }
    return spv::ImageFormat::Unknown;
}

} // namespace


Sirit::Id Builder::DwordRuntimeArray() {
    if (dword_array_.value != 0) {
        return dword_array_;
    }
    // Sirit caches type declarations: two TypeRuntimeArray u32 calls return the same id, and
    // decorating it twice is invalid SPIR-V ("decorated with ArrayStride multiple times").
    const Sirit::Id array = module_.TypeRuntimeArray(T(Basic::U32));
    module_.Decorate(array, spv::Decoration::ArrayStride, 4u);
    dword_array_ = array;
    return dword_array_;
}

Sirit::Id Builder::BufferStruct() {
    if (buffer_struct_.value != 0) {
        return buffer_struct_;
    }
    const Sirit::Id array = DwordRuntimeArray();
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
                     ::Shader::AbiV2::ResourceBindingForSlot(binding_slot_, slot));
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
                     ::Shader::AbiV2::ConstantTableBindingForSlot(binding_slot_, key));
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
        const auto args = program_.Args(inst);
        if (args.empty()) {
            break;
        }
        value = args[0];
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
    const auto args = program_.Args(inst);
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg >= args.size()) {
        return 0xFFFFFFFFu;
    }
    return ConstantRoot(args[mem.resource_arg]);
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
                     ::Shader::AbiV2::ResourceBindingForSlot(binding_slot_, slot));
    buffer_vars_[slot] = var;
    return var;
}

u32 Builder::BufferOrdinal(u32 slot) const {
    u32 ordinal = 0;
    for (u32 i = 0; i < slot && i < plan_.resources.size(); ++i) {
        if (plan_.resources[i].kind == Plan::ResourceKind::Buffer) {
            ++ordinal;
        }
    }
    return ordinal;
}

u32 Builder::TableBufferIndex(u32 slot) const {
    if (slot >= plan_.resources.size()) {
        return ::Shader::AbiV2::TableBuffers;
    }
    // The vertex stage's half comes first, then the fragment stage's.
    return ::Shader::AbiV2::TableStageBase(stage_ == Stage::Vertex) + BufferOrdinal(slot);
}

Sirit::Id Builder::UserDataVar() {
    uses_flat_ud_ = true;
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

Sirit::Id Builder::ImageSampledType(const ImageSpecialization* spec) {
    if (spec == nullptr) {
        return T(Basic::F32);
    }
    switch (spec->sample) {
    case ImageSampleClass::UInt:
        return T(Basic::U32);
    case ImageSampleClass::SInt:
        return T(Basic::I32);
    case ImageSampleClass::Float:
        break;
    }
    return T(Basic::F32);
}

Sirit::Id Builder::ImageResultBits(Sirit::Id value, const ImageSpecialization* spec) {
    if (spec != nullptr && spec->num_conversion != Gcn::NumberConversion::None) {
        // The old frontend's ApplyReadNumberConversionVec4 runs on the fetched texel; the old
        // frontend's regex applies the sRGB curve for SrgbToNorm (ApplyGammaToLinear). The
        // converted value is float, so the VGPR word is its bitcast, not the raw texel bits.
        const Sirit::Id converted =
            spec->num_conversion == Gcn::NumberConversion::SrgbToNorm
                ? DegammaChannel(AsF32(value))
                : ReadComponentConversion(value, spec->num_conversion);
        return module_.OpBitcast(T(Basic::U32), converted);
    }
    if (spec == nullptr || spec->sample == ImageSampleClass::Float ||
        spec->sample == ImageSampleClass::UInt) {
        // Float texels are already the VGPR float bits; a U32 texel's bits are the same word.
        return spec != nullptr && spec->sample == ImageSampleClass::UInt
                   ? value
                   : module_.OpBitcast(T(Basic::U32), value);
    }
    return module_.OpBitcast(T(Basic::U32), value);
}

Sirit::Id Builder::ImageType(const Plan::Resource& resource) {
    const ImageSpecialization* spec = ImageSpec(resource.slot);
    const bool storage = IsStorageImageUsage(resource);
    const bool read = storage && (resource.usage & Plan::UsageLoad) != 0;
    // A cube T# is a 2-D array view whether or not the instruction carries DA: the hardware
    // turns (ma, sc, tc) into (s, t, face).
    const bool arrayed = spec != nullptr
                             ? spec->arrayed
                             : (resource.usage & Plan::UsageArray) != 0;
    spv::Dim dim = spv::Dim::Dim2D;
    if (spec != nullptr) {
        dim = spec->dim == ImageDim::Dim1D   ? spv::Dim::Dim1D
              : spec->dim == ImageDim::Dim3D ? spv::Dim::Dim3D
                                             : spv::Dim::Dim2D;
    }
    // A compare (PCF) sample uses OpImage*Dref*, which requires a depth image. Depth = 1 also
    // permits ordinary sampling of the same image, so one descriptor still serves both uses.
    const u32 depth = !storage && dim == spv::Dim::Dim2D &&
                              (resource.usage & Plan::UsageCompare) != 0
                          ? 1u
                          : 0u;
    // SPIR-V keeps the 1-D dimension outside the core Shader capability: a sampled 1-D view
    // needs Sampled1D, a storage one Image1D. The other dimensions this emitter uses are core.
    if (dim == spv::Dim::Dim1D) {
        module_.AddCapability(storage ? spv::Capability::Image1D : spv::Capability::Sampled1D);
    }
    return module_.TypeImage(ImageSampledType(spec), dim, depth, arrayed, false,
                             storage ? 2 : 1,
                             // A write-only storage image is declared format-less: the guest T#
                             // format is per dispatch and the binder's view carries it (as the
                             // old backend's ImageFormat::Unknown for non-atomic storage
                             // images). A read or atomic one needs the concrete format (SPIR-V
                             // has no format for a texel pointer, and the device does not
                             // request shaderStorageImageReadWithoutFormat against it).
                             DeclaredImageFormat(spec));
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
                     ::Shader::AbiV2::ResourceBindingForSlot(binding_slot_, slot));
    image_vars_[slot] = var;
    image_storage_[slot] = IsStorageImageUsage(resource) ? 1 : 0;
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
                     ::Shader::AbiV2::ResourceBindingForSlot(binding_slot_, slot));
    sampler_vars_[slot] = var;
    return var;
}

u32 Builder::BindlessOrdinal(u32 slot, Plan::ResourceKind kind) const {
    u32 ordinal = 0;
    for (u32 i = 0; i < slot && i < plan_.resources.size(); ++i) {
        if (plan_.resources[i].kind == kind) {
            ++ordinal;
        }
    }
    return ordinal;
}

Sirit::Id Builder::BindlessImageArray(::Shader::AbiV2::BindlessImageKind kind,
                                      Sirit::Id element) {
    Sirit::Id& cached = bindless_images_var_[u32(kind)];
    if (cached.value != 0) {
        return cached;
    }
    module_.AddExtension("SPV_EXT_descriptor_indexing");
    module_.AddCapability(spv::Capability::ShaderNonUniform);
    // The same capability covers dynamically indexed arrays of samplers and sampled images
    // (Vulkan's shaderSampledImageArrayDynamicIndexing); NonUniform additionally needs the
    // non-uniform variant.
    module_.AddCapability(spv::Capability::SampledImageArrayDynamicIndexing);
    module_.AddCapability(spv::Capability::SampledImageArrayNonUniformIndexing);
    const u32 length = ::Shader::AbiV2::BindlessImageCapacity[u32(kind)];
    const Sirit::Id array = module_.TypeArray(element, ConstU32(length));
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, array);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "bindless_images_" + std::to_string(u32(kind)));
    module_.Decorate(var, spv::Decoration::DescriptorSet, ::Shader::AbiV2::BindlessSet);
    module_.Decorate(var, spv::Decoration::Binding,
                     ::Shader::AbiV2::BindlessImageBinding(kind));
    cached = var;
    return var;
}

Sirit::Id Builder::BindlessSamplerArray(Sirit::Id element) {
    if (bindless_samplers_var_.value != 0) {
        return bindless_samplers_var_;
    }
    module_.AddExtension("SPV_EXT_descriptor_indexing");
    module_.AddCapability(spv::Capability::ShaderNonUniform);
    module_.AddCapability(spv::Capability::SampledImageArrayDynamicIndexing);
    module_.AddCapability(spv::Capability::SampledImageArrayNonUniformIndexing);
    const Sirit::Id array = module_.TypeArray(element, ConstU32(::Shader::AbiV2::BindlessSamplerCapacity));
    const Sirit::Id pointer = Ptr(spv::StorageClass::UniformConstant, array);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::UniformConstant);
    module_.Name(var, "bindless_samplers");
    module_.Decorate(var, spv::Decoration::DescriptorSet, ::Shader::AbiV2::BindlessSet);
    module_.Decorate(var, spv::Decoration::Binding, ::Shader::AbiV2::BindlessSamplerBinding);
    bindless_samplers_var_ = var;
    return var;
}

Sirit::Id Builder::BindlessIndex(bool image, u32 ordinal) {
    // In table mode the PushData block is only the row index plus the two index arrays.
    const u32 member = table_ ? (image ? 1u : 2u) : (image ? 8u : 9u);
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::PushConstant, T(Basic::U32)), PushData(), ConstU32(member),
        ConstU32(ordinal));
    const Sirit::Id index = module_.OpLoad(T(Basic::U32), pointer);
    // The binder writes the slot of this draw's view; a non-uniform decoration is what the
    // descriptor-indexing rules require on an array index the driver may not fold.
    module_.Decorate(index, spv::Decoration::NonUniform);
    return index;
}

Sirit::Id Builder::LoadImage(u32 slot, Sirit::Id image_type) {
    const Plan::Resource& resource = plan_.resources[slot];
    // With BB_V2_BINDLESS_ALL=0 a 1-D/3-D/cube/integer image keeps its set-0 descriptor and the
    // stage's plain 2-D images stay in the set-1 arrays (the dense ordinal still counts every
    // plan image, as the binder does). With the flag on every sampled kind has an array.
    if (bindless_ != nullptr &&
        ImageBindlessEligible(resource, ImageSpec(slot), bindless_all_)) {
        const u32 ordinal = BindlessOrdinal(slot, Plan::ResourceKind::Image);
        if (ordinal >= bindless_->image_count) {
            return {};
        }
        const auto kind = BindlessImageKindOf(resource, ImageSpec(slot));
        const Sirit::Id array = BindlessImageArray(kind, image_type);
        const Sirit::Id pointer =
            Ptr(spv::StorageClass::UniformConstant, image_type);
        const Sirit::Id element = module_.OpAccessChain(
            pointer, array, BindlessIndex(true, ordinal));
        return module_.OpLoad(image_type, element);
    }
    return module_.OpLoad(image_type, ImageVar(slot));
}

Sirit::Id Builder::LoadSampler(u32 slot) {
    if (bindless_ != nullptr) {
        const u32 ordinal = BindlessOrdinal(slot, Plan::ResourceKind::Sampler);
        if (ordinal >= bindless_->sampler_count) {
            return {};
        }
        const Sirit::Id sampler_type = module_.TypeSampler();
        const Sirit::Id array = BindlessSamplerArray(sampler_type);
        const Sirit::Id element = module_.OpAccessChain(
            Ptr(spv::StorageClass::UniformConstant, sampler_type), array,
            BindlessIndex(false, ordinal));
        return module_.OpLoad(sampler_type, element);
    }
    return module_.OpLoad(module_.TypeSampler(), SamplerVar(slot));
}

bool Builder::DeclareResources() {
    buffer_vars_.assign(plan_.resources.size(), {});
    buffer_byte_vars_.assign(plan_.resources.size(), {});
    buffer_half_vars_.assign(plan_.resources.size(), {});
    image_vars_.assign(plan_.resources.size(), {});
    sampler_vars_.assign(plan_.resources.size(), {});
    image_storage_.assign(plan_.resources.size(), 0);
    if (bindless_ != nullptr) {
        u32 images = 0;
        u32 samplers = 0;
        // One SPIR-V image type per set-1 array: the arrayed and depth bits pick the array, and
        // every resource of one kind must agree on the rest of the type (dim, MS, format).
        std::array<Sirit::Id, ::Shader::AbiV2::BindlessImageKindCount> first_image_type{};
        for (const auto& resource : plan_.resources) {
            if (resource.kind == Plan::ResourceKind::Image) {
                // The dense ordinal counts every plan image (the binder increments it for the
                // set-0 ones too), but only the eligible classes live in the arrays.
                ++images;
                if (!ImageBindlessEligible(resource, ImageSpec(resource.slot), bindless_all_)) {
                    continue;
                }
                const auto kind = BindlessImageKindOf(resource, ImageSpec(resource.slot));
                const Sirit::Id type = ImageType(resource);
                Sirit::Id& first = first_image_type[u32(kind)];
                if (first.value == 0) {
                    first = type;
                } else if (type.value != first.value) {
                    return Fail("bindless_type", "image types differ within one array");
                }
            } else if (resource.kind == Plan::ResourceKind::Sampler) {
                ++samplers;
            }
        }
        if (images != bindless_->image_count || samplers != bindless_->sampler_count) {
            return Fail("bindless_count", "plan counts differ");
        }
    } else if (ready_ != nullptr && ready_->allow_images) {
        std::array<Sirit::Id, ::Shader::AbiV2::BindlessImageKindCount> first_image_type{};
        for (const auto& resource : plan_.resources) {
            if (resource.kind != Plan::ResourceKind::Image) {
                continue;
            }
            if (IsStorageImageUsage(resource) ||
                !ImageBindlessEligible(resource, ImageSpec(resource.slot), true)) {
                return Fail("ready_resource", "t#-bindless");
            }
            const auto kind = BindlessImageKindOf(resource, ImageSpec(resource.slot));
            const Sirit::Id type = ImageType(resource);
            Sirit::Id& first = first_image_type[u32(kind)];
            if (first.value == 0) {
                first = type;
            } else if (type.value != first.value) {
                return Fail("ready_image_type", "image types differ within one array");
            }
        }
    }
    return true;
}

bool BindlessCompatible(const Plan::Plan& plan, Stage stage,
                        const std::vector<ImageSpecialization>* images_specs, bool all) {
    if (stage != Stage::Fragment) {
        return false;
    }
    u32 images = 0;
    u32 eligible_images = 0;
    u32 samplers = 0;
    for (const auto& resource : plan.resources) {
        if (resource.kind == Plan::ResourceKind::Image) {
            const bool storage = (resource.usage & Plan::UsageStore) != 0;
            if (storage ||
                (resource.usage & (Plan::UsageSample | Plan::UsageGather | Plan::UsageLoad)) == 0) {
                return false;
            }
            ++images;
            if (ImageBindlessEligible(
                    resource, FindImageSpecialization(images_specs, resource.slot), all)) {
                ++eligible_images;
            }
        } else if (resource.kind == Plan::ResourceKind::Sampler) {
            ++samplers;
        }
    }
    // The images may mix plain 2D, 2D array, depth compare and (with BB_V2_BINDLESS_ALL) the
    // 1-D/3-D/integer forms: set 1 has one array per SPIR-V image type. With the flag off a
    // 1-D/3-D/cube/integer image stays on set 0 while the rest of the stage keeps the arrays.
    // An image-less program gains nothing from them.
    return eligible_images != 0 && images <= ::Shader::AbiV2::BindlessMaxStageImages &&
           samplers <= ::Shader::AbiV2::BindlessMaxStageSamplers;
}

bool TableCompatible(const Plan::Plan& plan, bool allow_writable, bool allow_formatted) {
    if (allow_writable) {
        for (const auto& use : plan.dynamic) {
            if (use.kind == Plan::ResourceKind::Buffer) {
                return false;
            }
        }
    }
    u32 buffers = 0;
    u32 unsupported = 0;
    if (!allow_writable) {
        unsupported |= Plan::UsageWrite | Plan::UsageAtomic | Plan::UsageStore;
    }
    if (!allow_formatted) {
        unsupported |= Plan::UsageFormatted;
    }
    for (const auto& resource : plan.resources) {
        if (resource.kind == Plan::ResourceKind::Buffer) {
            if ((resource.usage & unsupported) != 0) {
                return false;
            }
            if (++buffers > ::Shader::AbiV2::TableStageBuffers) {
                return false;
            }
        } else if (resource.kind == Plan::ResourceKind::Gds ||
                   resource.kind == Plan::ResourceKind::Shared) {
            return false;
        }
    }
    return true;
}

BindlessInfo BindlessInfoFor(const Plan::Plan& plan) {
    BindlessInfo info{
        .image_binding = ::Shader::AbiV2::BindlessImageBinding2D,
        .sampler_binding = ::Shader::AbiV2::BindlessSamplerBinding,
        .push_offset = ::Shader::AbiV2::BindlessPushOffset,
    };
    for (const auto& resource : plan.resources) {
        if (resource.kind == Plan::ResourceKind::Image) {
            ++info.image_count;
        } else if (resource.kind == Plan::ResourceKind::Sampler) {
            ++info.sampler_count;
        }
    }
    return info;
}

} // namespace GcnV2::Spirv
