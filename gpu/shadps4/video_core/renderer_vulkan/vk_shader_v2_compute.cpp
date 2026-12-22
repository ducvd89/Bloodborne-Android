// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_shader_v2_compute.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <optional>
#include <span>
#include <string>

#include "common/hash.h"
#include "core/emulator_settings.h"
#include "shader/abi_v2/bindings.h"
#include "shader/v2/pipeline.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/plan/sampler_edits.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "video_core/amdgpu/regs_shader.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_compute_pipeline.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/renderer_vulkan/vk_shader_v2.h"

extern "C" int runtime_memory_is_mapped(uintptr_t address, uint64_t size);

namespace Vulkan {

namespace {

using Kind = GcnV2::Plan::ResourceKind;
using RefKind = GcnV2::Plan::RefKind;

constexpr u32 WaveSize = 64;
constexpr u32 UserDataBinding = 65535; ///< the module's flat user-data record
constexpr u64 AddressMask = 0xFFFFFFFFFFFFull;

u32 ConstantBinding(u32 root) {
    return Shader::AbiV2::ConstantTableBindingForSlot(Shader::AbiV2::StageSlotCompute, root);
}

/// The words of guest memory the module's table reads need; unmapped words read as zero, as the
/// old SRT walker's fault handler makes them.
void ReadGuest(VAddr address, std::span<u32> out) {
    const u64 bytes = out.size_bytes();
    if (address != 0 && runtime_memory_is_mapped(address, bytes)) {
        std::memcpy(out.data(), reinterpret_cast<const void*>(address), bytes);
        return;
    }
    for (size_t i = 0; i < out.size(); ++i) {
        const VAddr word = address + i * sizeof(u32);
        out[i] = 0;
        if (word != 0 && runtime_memory_is_mapped(word, sizeof(u32))) {
            std::memcpy(&out[i], reinterpret_cast<const void*>(word), sizeof(u32));
        }
    }
}

/// The dwords of one V#/T#/S#: flat user data, immediate bits, or a guest table behind a
/// user-data pointer. False when they cannot be read.
bool Resolve(const GcnV2::Plan::Resource& resource, std::span<const u32> flat,
             std::array<u32, 8>& dwords) {
    dwords = {};
    for (u32 i = 0; i < resource.dwords && i < dwords.size(); ++i) {
        const auto& source = resource.sources[i];
        if (source.table) {
            if (source.root + 1 >= flat.size()) {
                return false;
            }
            const u64 table =
                (u64(flat[source.root]) | (u64(flat[source.root + 1]) << 32)) & AddressMask;
            const VAddr at = table + source.offset;
            if (table == 0 || !runtime_memory_is_mapped(at, sizeof(u32))) {
                return false;
            }
            std::memcpy(&dwords[i], reinterpret_cast<const void*>(at), sizeof(u32));
        } else if (source.kind == RefKind::UserData) {
            const u32 index = source.root + source.offset / 4;
            if (index >= flat.size()) {
                return false;
            }
            dwords[i] = flat[index];
        } else {
            dwords[i] = u32(source.value);
        }
    }
    return true;
}

/// V#/T#/S# words from user data, immediates or one table per descriptor.
bool BindableSources(const GcnV2::Plan::Resource& resource) {
    u32 table_root = ~0u;
    for (u32 i = 0; i < resource.dwords && i < 8; ++i) {
        const auto& source = resource.sources[i];
        if (source.modified != 0) {
            return false;
        }
        if (source.table) {
            if (source.kind != RefKind::UserData ||
                (table_root != ~0u && table_root != source.root)) {
                return false;
            }
            table_root = source.root;
        } else if (source.kind != RefKind::UserData && source.kind != RefKind::Immediate) {
            return false;
        }
    }
    return true;
}

/// The program-only part of upstream's compute gate. Empty: bindable.
std::string BindablePlan(const GcnV2::Plan::Plan& plan) {
    if (!plan.dynamic.empty()) {
        return "plan_dynamic";
    }
    for (const auto& resource : plan.resources) {
        switch (resource.kind) {
        case Kind::Shared:
        case Kind::Gds:
            break;
        case Kind::Constant:
            if (resource.ref != RefKind::UserData || resource.source_count != 1 ||
                resource.sources[0].kind != RefKind::UserData) {
                return "plan_constant_ref";
            }
            break;
        case Kind::Buffer:
            if (resource.ref != RefKind::UserData || resource.dwords != 4 ||
                resource.source_count != 4 || !BindableSources(resource)) {
                return "plan_buffer_ref";
            }
            break;
        case Kind::Image:
            if (resource.dwords != 8 || !BindableSources(resource)) {
                return "plan_image_ref";
            }
            if ((resource.usage & GcnV2::Plan::UsageStore) != 0 &&
                (resource.usage & (GcnV2::Plan::UsageSample | GcnV2::Plan::UsageGather)) != 0) {
                return "plan_storage_image";
            }
            if ((resource.usage & GcnV2::Plan::UsageGatherLevelZero) != 0) {
                return "plan_gather_lz";
            }
            break;
        case Kind::Sampler:
            if (resource.dwords != 4 || !BindableSources(resource)) {
                return "plan_sampler_ref";
            }
            break;
        }
    }
    return {};
}

/// The image and sampler types of this dispatch's T#s and S#s, which the module declares (after
/// upstream's FillComputeSpecializations). Empty: supported.
std::string FillSpecializations(const GcnV2::Plan::Plan& plan, std::span<const u32> flat,
                                bool write_without_format, GcnV2::Spirv::ComputeInfo& compute) {
    bool force_degamma = false;
    for (const auto& resource : plan.resources) {
        std::array<u32, 8> dwords{};
        if (resource.kind != Kind::Sampler || !Resolve(resource, flat, dwords)) {
            continue;
        }
        Gcn::Sampler sharp{};
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        if (!sharp) {
            continue;
        }
        const bool unnormalized = sharp.force_unnormalized != 0;
        const bool degamma = sharp.force_degamma != 0;
        if (unnormalized || degamma) {
            compute.samplers.push_back({resource.slot, unnormalized, degamma});
            force_degamma |= degamma;
        }
    }
    std::ranges::sort(compute.samplers, {}, &GcnV2::Spirv::SamplerSpecialization::slot);
    for (const auto& resource : plan.resources) {
        std::array<u32, 8> dwords{};
        if (resource.kind != Kind::Image || !Resolve(resource, flat, dwords)) {
            continue;
        }
        AmdGpu::Image sharp{};
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        if (!sharp || !sharp.Valid()) {
            continue;
        }
        if (sharp.GetNumberConversion() != AmdGpu::NumberConversion::None) {
            return "image_format";
        }
        GcnV2::Spirv::ImageSpecialization spec{};
        spec.slot = resource.slot;
        const bool arrayed = (resource.usage & GcnV2::Plan::UsageArray) != 0;
        switch (sharp.GetViewType(arrayed)) {
        case AmdGpu::ImageType::Color1D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            break;
        case AmdGpu::ImageType::Color1DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim1D;
            spec.arrayed = true;
            break;
        case AmdGpu::ImageType::Color2D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            break;
        case AmdGpu::ImageType::Color2DArray:
            spec.dim = GcnV2::Spirv::ImageDim::Dim2D;
            spec.arrayed = true;
            break;
        case AmdGpu::ImageType::Color3D:
            spec.dim = GcnV2::Spirv::ImageDim::Dim3D;
            break;
        default:
            return "image_dim"; // multisampled included: v2 has no sample path for it
        }
        spec.cube = sharp.IsCube();
        switch (AmdGpu::GetNumberClass(sharp.GetNumberFmt())) {
        case AmdGpu::NumberClass::Uint:
            spec.sample = GcnV2::Spirv::ImageSampleClass::UInt;
            break;
        case AmdGpu::NumberClass::Sint:
            spec.sample = GcnV2::Spirv::ImageSampleClass::SInt;
            break;
        default:
            spec.sample = GcnV2::Spirv::ImageSampleClass::Float;
            break;
        }
        spec.is_srgb = force_degamma && sharp.GetNumberFmt() == AmdGpu::NumberFormat::Srgb;
        if (GcnV2::Spirv::IsStorageImageUsage(resource)) {
            spec.storage_swizzle = GcnV2::Spirv::PackStorageSwizzle(sharp.DstSelect());
            const bool atomic = (resource.usage & GcnV2::Plan::UsageAtomic) != 0;
            const bool read = (resource.usage & GcnV2::Plan::UsageLoad) != 0;
            const bool write = (resource.usage & GcnV2::Plan::UsageStore) != 0;
            if (sharp.GetDataFmt() == AmdGpu::DataFormat::FormatInvalid ||
                AmdGpu::IsBlockCoded(sharp.GetDataFmt())) {
                return "storage_image_format";
            }
            if (atomic || (read && write)) {
                // Only the one-channel 32-bit formats have a concrete module format.
                if (sharp.GetDataFmt() != AmdGpu::DataFormat::Format32) {
                    return "storage_image_format";
                }
                using Format = GcnV2::Spirv::ImageFormatClass;
                spec.format = spec.sample == GcnV2::Spirv::ImageSampleClass::UInt
                                  ? Format::R32Uint
                              : spec.sample == GcnV2::Spirv::ImageSampleClass::SInt
                                  ? Format::R32Sint
                                  : Format::R32Float;
                if (atomic && spec.format == Format::R32Float) {
                    return "storage_image_format";
                }
            } else if (write && !write_without_format) {
                return "storage_image_format";
            }
        }
        if (spec.dim != GcnV2::Spirv::ImageDim::Dim2D || spec.cube ||
            spec.sample != GcnV2::Spirv::ImageSampleClass::Float ||
            spec.format != GcnV2::Spirv::ImageFormatClass::Unknown || spec.storage_swizzle != 0) {
            compute.images.push_back(spec);
        }
    }
    return {};
}

/// The old backend's float controls of the dispatch (upstream render/v2_float_modes.cpp): a
/// module without them runs in whatever mode was left behind.
GcnV2::Spirv::FloatModes FloatModes(const AmdGpu::ComputeProgram& cs,
                                    const Shader::Profile& profile, bool uses_fp16,
                                    bool uses_fp64) {
    using enum AmdGpu::FpDenormMode;
    using enum AmdGpu::FpRoundMode;
    const auto denorm32 = cs.settings.fp_denorm_mode32;
    const auto denorm64 = cs.settings.fp_denorm_mode64;
    const auto round32 = cs.settings.fp_round_mode32;
    const auto round64 = cs.settings.fp_round_mode64;
    GcnV2::Spirv::FloatModes modes;
    modes.denorm_flush32 = denorm32 == InOutFlush && profile.support_fp32_denorm_flush;
    modes.round_to_zero32 = round32 == ToZero && profile.support_fp32_round_to_zero;
    if ((uses_fp16 || uses_fp64) &&
        (denorm64 == denorm32 || profile.supports_denorm_behavior_independence)) {
        if (denorm64 == InOutFlush) {
            modes.denorm_flush16 = profile.support_fp16_denorm_flush;
            modes.denorm_flush64 = profile.support_fp64_denorm_flush;
        } else if (denorm64 == InOutAllow) {
            modes.denorm_preserve16 = profile.support_fp16_denorm_preserve;
            modes.denorm_preserve64 = profile.support_fp64_denorm_preserve;
        }
    }
    if ((uses_fp16 || uses_fp64) &&
        (round64 == round32 || profile.supports_rounding_mode_independence) && round64 == ToZero) {
        modes.round_to_zero16 = uses_fp16 && profile.support_fp16_round_to_zero;
        modes.round_to_zero64 = uses_fp64 && profile.support_fp64_round_to_zero;
    }
    return modes;
}

/// The set-0 bindings a module declares.
std::vector<u32> DeclaredBindings(std::span<const u32> spirv) {
    constexpr u32 OpDecorate = 71, DecorationBinding = 33;
    std::vector<u32> out;
    for (size_t at = 5; at < spirv.size();) {
        const u32 words = spirv[at] >> 16;
        if (words == 0 || at + words > spirv.size()) {
            break;
        }
        if ((spirv[at] & 0xffff) == OpDecorate && words >= 4 &&
            spirv[at + 2] == DecorationBinding) {
            out.push_back(spirv[at + 3]);
        }
        at += words;
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

class V2ComputePipeline final : public Pipeline {
public:
    V2ComputePipeline(const Instance& instance, Scheduler& scheduler, DescriptorHeap& desc_heap,
                      const Shader::Profile& profile)
        : Pipeline{instance, scheduler, desc_heap, profile, VK_NULL_HANDLE, true} {}

    ~V2ComputePipeline() override {
        if (module) {
            instance.GetDevice().destroyShaderModule(module);
        }
    }

    /// No driver pipeline cache: nothing of a v2 pipeline is written to disk.
    bool Build(std::span<const u32> spirv,
               std::span<const vk::DescriptorSetLayoutBinding> bindings) {
        const auto device = instance.GetDevice();
        module = CompileSPV(spirv, device);
        uses_push_descriptors = bindings.size() < instance.MaxPushDescriptors();
        const vk::DescriptorSetLayoutCreateInfo set_ci = {
            .flags = uses_push_descriptors
                         ? vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR
                         : vk::DescriptorSetLayoutCreateFlags{},
            .bindingCount = static_cast<u32>(bindings.size()),
            .pBindings = bindings.data(),
        };
        auto [set_result, set] = device.createDescriptorSetLayoutUnique(set_ci);
        if (set_result != vk::Result::eSuccess) {
            return false;
        }
        desc_layout = std::move(set);
        const vk::DescriptorSetLayout set_layout = *desc_layout;
        const vk::PushConstantRange push_constants = {
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
            .offset = 0,
            .size = sizeof(Shader::PushData),
        };
        const vk::PipelineLayoutCreateInfo layout_ci = {
            .setLayoutCount = 1,
            .pSetLayouts = &set_layout,
            .pushConstantRangeCount = 1,
            .pPushConstantRanges = &push_constants,
        };
        auto [layout_result, layout] = device.createPipelineLayoutUnique(layout_ci);
        if (layout_result != vk::Result::eSuccess) {
            return false;
        }
        pipeline_layout = std::move(layout);
        const vk::PipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup = {
            .requiredSubgroupSize = WaveSize,
        };
        const vk::ComputePipelineCreateInfo pipeline_ci = {
            .stage =
                {
                    .pNext = &subgroup,
                    .stage = vk::ShaderStageFlagBits::eCompute,
                    .module = module,
                    .pName = "main",
                },
            .layout = *pipeline_layout,
        };
        auto [result, handle] = device.createComputePipelineUnique(VK_NULL_HANDLE, pipeline_ci);
        if (result != vk::Result::eSuccess) {
            return false;
        }
        pipeline = std::move(handle);
        return true;
    }

private:
    vk::ShaderModule module{};
};

} // namespace

struct ShaderV2Compute::Program {
    std::string reason; ///< empty: translates and binds
    GcnV2::Plan::Plan plan;
};

struct ShaderV2Compute::Variant {
    std::unique_ptr<V2ComputePipeline> pipeline; ///< null: refused
    std::vector<u32> bindings;                   ///< the module's, sorted
    GcnV2::Plan::Plan plan;
    bool Declares(u32 binding) const {
        return std::ranges::binary_search(bindings, binding);
    }
};

ShaderV2Compute::ShaderV2Compute(const Instance& instance_, Scheduler& scheduler_,
                                 DescriptorHeap& desc_heap_, const Shader::Profile& profile_)
    : instance{instance_}, scheduler{scheduler_}, desc_heap{desc_heap_}, profile{profile_} {}

ShaderV2Compute::~ShaderV2Compute() = default;

ShaderV2Compute::Bound* ShaderV2Compute::Prepare(const ComputePipeline& old_pipeline,
                                                       const AmdGpu::ComputeProgram& cs,
                                                       const Pipeline::DescriptorWrites& writes,
                                                       const Shader::PushData& push_data,
                                                       VideoCore::StreamBuffer& stream) {
    const Shader::Info& info = old_pipeline.GetStage(Shader::SwStage::Compute);
    const std::span<const u32> code{old_pipeline.v2_code};
    if (code.empty() || !ShaderV2::Allowed(info.pgm_hash)) {
        return nullptr;
    }
    const auto refuse = [](const char* reason) -> Bound* {
        ShaderV2::NoteFallback(ShaderV2::Stage::Compute, reason);
        return nullptr;
    };
    if (EmulatorSettings.IsPatchShaders()) {
        return refuse("patched_shaders");
    }
    const std::span<const u32> flat = info.FlatUserData();

    GcnV2::Spirv::ComputeInfo compute{};
    compute.num_thread = {u32(cs.num_thread_x.full), u32(cs.num_thread_y.full),
                          u32(cs.num_thread_z.full)};
    compute.tgid_enable = {cs.IsTgidEnabled(0), cs.IsTgidEnabled(1), cs.IsTgidEnabled(2)};
    compute.user_data_dwords = cs.settings.num_user_regs;
    compute.lds_size = cs.SharedMemSize();
    compute.float_modes = FloatModes(cs, profile, info.uses_fp16, info.uses_fp64);

    const GcnV2::Plan::BufferFormatFetcher fetch = [flat](const GcnV2::Plan::Resource& resource,
                                                          Gcn::Buffer& sharp) {
        // Formats from tables are not part of the old permutation's key: refused.
        std::array<u32, 8> dwords{};
        if (resource.dwords != 4 || std::ranges::any_of(resource.sources, &GcnV2::Plan::DwordSource::table) ||
            !Resolve(resource, flat, dwords)) {
            return false;
        }
        std::memcpy(&sharp, dwords.data(), sizeof(sharp));
        return true;
    };
    const auto translate = [&] {
        GcnV2::TranslateOptions options;
        options.subgroup_size = WaveSize;
        options.compute = &compute;
        options.user_data_binding = UserDataBinding;
        options.formats = &fetch;
        options.program_hash = info.pgm_hash;
        return GcnV2::Translate(code, GcnV2::Spirv::Stage::Compute, options);
    };

    // The plan is the program's alone; it names the T#s and S#s whose types the module declares.
    auto& program = programs[info.pgm_hash];
    if (!program) {
        program = std::make_unique<Program>();
        auto translation = translate();
        if (!translation.ok) {
            program->reason = translation.reason.empty() ? "translate" : translation.reason;
        } else {
            program->reason = BindablePlan(translation.plan);
            if (program->reason.empty() && translation.plan.shared_uses != 0 &&
                compute.lds_size == 0) {
                program->reason = "compute_lds";
            }
            program->plan = std::move(translation.plan);
        }
        if (!program->reason.empty()) {
            ShaderV2::NoteProgram(ShaderV2::Stage::Compute, info.pgm_hash, program->reason);
        }
    }
    if (!program->reason.empty()) {
        return refuse(program->reason.c_str());
    }
    const std::string unsupported = FillSpecializations(
        program->plan, flat, instance.IsStorageImageWriteWithoutFormatEnabled(), compute);
    if (!unsupported.empty()) {
        return refuse(unsupported.c_str());
    }

    u64 key = HashCombine(old_pipeline.Key(), u64(compute.user_data_dwords));
    for (u32 i = 0; i < 3; ++i) {
        key = HashCombine(key, u64(compute.num_thread[i]) | (u64(compute.tgid_enable[i]) << 32));
    }
    key = HashCombine(key, u64(compute.lds_size));
    const auto& modes = compute.float_modes;
    key = HashCombine(key, u64(modes.denorm_flush16) | u64(modes.denorm_flush32) << 1 |
                               u64(modes.denorm_flush64) << 2 |
                               u64(modes.denorm_preserve16) << 3 |
                               u64(modes.denorm_preserve64) << 4 |
                               u64(modes.round_to_zero16) << 5 |
                               u64(modes.round_to_zero32) << 6 |
                               u64(modes.round_to_zero64) << 7);
    for (const auto& image : compute.images) {
        key = HashCombine(key, u64(image.slot) | (u64(image.dim) << 16) |
                                   (u64(image.arrayed) << 20) | (u64(image.cube) << 21) |
                                   (u64(image.sample) << 22) | (u64(image.format) << 26) |
                                   (u64(image.is_srgb) << 31) |
                                   (u64(image.storage_swizzle) << 32));
    }
    for (const auto& sampler : compute.samplers) {
        key = HashCombine(key, u64(sampler.slot) | (u64(sampler.force_unnormalized) << 32) |
                                   (u64(sampler.force_degamma) << 33));
    }

    auto& variant = variants[key];
    if (!variant) {
        variant = std::make_unique<Variant>();
        std::string reason;
        auto translation = translate();
        if (!translation.ok) {
            reason = translation.reason.empty() ? "translate" : translation.reason;
        }
        if (reason.empty() && compute.lds_size > instance.GetPhysicalDevice()
                                                      .getProperties()
                                                      .limits.maxComputeSharedMemorySize) {
            reason = "compute_lds";
        }
#ifdef BB_HAVE_SPIRV_TOOLS
        // The device build has no SPIRV-Tools: modules are validated by the host tests only.
        if (std::string errors;
            reason.empty() && !GcnV2::ValidateModule(translation.spirv, errors)) {
            reason = "invalid";
        }
#endif
        if (reason.empty() &&
            ShaderV2::CapabilitiesSupported(instance, vk::ShaderStageFlagBits::eCompute,
                                            translation.spirv, reason)) {
            variant->plan = std::move(translation.plan);
            variant->bindings = DeclaredBindings(translation.spirv);
            std::vector<vk::DescriptorSetLayoutBinding> layout;
            const auto add = [&](u32 binding, vk::DescriptorType type) {
                if (variant->Declares(binding) &&
                    std::ranges::none_of(layout, [&](const auto& b) { return b.binding == binding; })) {
                    layout.push_back({.binding = binding,
                                      .descriptorType = type,
                                      .descriptorCount = 1,
                                      .stageFlags = vk::ShaderStageFlagBits::eCompute});
                }
            };
            add(UserDataBinding, vk::DescriptorType::eStorageBuffer);
            for (const auto& resource : variant->plan.resources) {
                switch (resource.kind) {
                case Kind::Constant:
                    add(ConstantBinding(resource.root), vk::DescriptorType::eStorageBuffer);
                    break;
                case Kind::Buffer:
                case Kind::Gds:
                    add(resource.slot, vk::DescriptorType::eStorageBuffer);
                    break;
                case Kind::Image:
                    add(resource.slot, GcnV2::Spirv::IsStorageImageUsage(resource)
                                           ? vk::DescriptorType::eStorageImage
                                           : vk::DescriptorType::eSampledImage);
                    break;
                case Kind::Sampler:
                    add(resource.slot, vk::DescriptorType::eSampler);
                    break;
                case Kind::Shared:
                    break;
                }
            }
            if (layout.size() != variant->bindings.size()) {
                reason = "unknown_binding";
            } else {
                auto built = std::make_unique<V2ComputePipeline>(instance, scheduler, desc_heap,
                                                                 profile);
                if (built->Build(translation.spirv, layout)) {
                    variant->pipeline = std::move(built);
                } else {
                    reason = "driver_pipeline";
                }
            }
        }
        ShaderV2::NoteProgram(ShaderV2::Stage::Compute, info.pgm_hash, reason);
    }
    if (!variant->pipeline) {
        return refuse("refused_program");
    }

    // The old layout: one write per buffer, then per image, then per sampler.
    const size_t num_buffers = info.buffers.size();
    const size_t num_images = info.images.size();
    if (writes.size() != num_buffers + num_images + info.samplers.size()) {
        return refuse("old_layout");
    }
    const bool paged = VideoCore::BufferCache::LayerPagedActive();
    std::array<AmdGpu::Buffer, Shader::NUM_BUFFERS> buffer_sharps{};
    for (size_t i = 0; i < num_buffers; ++i) {
        if (info.buffers[i].IsSpecial()) {
            continue;
        }
        buffer_sharps[i] = info.buffers[i].GetSharp(info);
        // A V# over nearly all memory is reached through the page table: not modelled here.
        if (Shader::IsPagedBuffer(paged, buffer_sharps[i])) {
            return refuse("paged_buffer");
        }
    }
    for (const auto& image : info.images) {
        if (image.mip_fallback_mode != Shader::MipStorageFallbackMode::None) {
            return refuse("mip_fallback");
        }
    }

    bound.pipeline = variant->pipeline.get();
    bound.push_data = push_data;
    bound.push_data.buf_offsets = {};
    bound.writes.clear();
    bound.image_infos.clear();
    bound.buffer_infos.clear();
    // Infos are appended while the writes are built; the pointers are set afterwards.
    struct Ref {
        bool image;
        size_t index;
    };
    std::vector<Ref> refs;
    const auto add_buffer = [&](u32 binding, const vk::DescriptorBufferInfo& buffer) {
        refs.push_back({false, bound.buffer_infos.size()});
        bound.buffer_infos.push_back(buffer);
        bound.writes.push_back({.dstBinding = binding,
                                .descriptorCount = 1,
                                .descriptorType = vk::DescriptorType::eStorageBuffer});
    };
    const auto add_image = [&](u32 binding, const vk::WriteDescriptorSet& old) {
        refs.push_back({true, bound.image_infos.size()});
        bound.image_infos.push_back(*old.pImageInfo);
        bound.writes.push_back({.dstBinding = binding,
                                .descriptorCount = 1,
                                .descriptorType = old.descriptorType});
    };
    const u64 alignment = instance.StorageMinAlignment();

    if (variant->Declares(UserDataBinding)) {
        // Every SGPR the module reads comes from this record (no packed push registers).
        std::array<u32, Shader::NUM_USER_DATA_REGS> padded{};
        std::span<const u32> words = flat;
        if (words.size() < padded.size()) {
            std::ranges::copy(words, padded.begin());
            words = padded;
        }
        const u64 offset = stream.Copy(words.data(), words.size_bytes(), alignment);
        add_buffer(UserDataBinding, {stream.Handle(), offset, words.size_bytes()});
    }

    u32 buffer_ordinal = 0;
    for (const auto& resource : variant->plan.resources) {
        const u32 ordinal = resource.kind == Kind::Buffer ? buffer_ordinal++ : 0;
        if (resource.kind == Kind::Shared || resource.kind == Kind::Constant ||
            !variant->Declares(resource.slot)) {
            continue;
        }
        std::array<u32, 8> dwords{};
        if (resource.kind != Kind::Gds && !Resolve(resource, flat, dwords)) {
            return refuse("unreadable_descriptor");
        }
        if (resource.kind == Kind::Gds || resource.kind == Kind::Buffer) {
            const bool written = (resource.usage & (GcnV2::Plan::UsageWrite |
                                                    GcnV2::Plan::UsageAtomic)) != 0;
            AmdGpu::Buffer sharp{};
            std::memcpy(&sharp, dwords.data(), sizeof(sharp));
            if (!sharp.Valid()) {
                sharp = AmdGpu::Buffer::Null();
            }
            // The old binding of the same V#, preferably with the same direction: it carries
            // the barrier and the invalidation of a write.
            size_t match = num_buffers;
            for (size_t i = 0; i < num_buffers; ++i) {
                const auto& old = info.buffers[i];
                const bool same =
                    resource.kind == Kind::Gds
                        ? old.buffer_type == Shader::BufferType::GdsBuffer
                        : !old.IsSpecial() &&
                              std::memcmp(&buffer_sharps[i], &sharp, sizeof(sharp)) == 0;
                if (!same || (written && !old.is_written)) {
                    continue;
                }
                match = i;
                if (old.is_written == written) {
                    break;
                }
            }
            if (match == num_buffers) {
                return refuse("buffer_mismatch");
            }
            add_buffer(resource.slot, *writes[match].pBufferInfo);
            if (resource.kind == Kind::Buffer) {
                bound.push_data.AddOffset(
                    Shader::AbiV2::BufferOffsetIndex(Shader::AbiV2::StageSlotCompute, ordinal),
                    push_data.buf_offsets[match]);
            }
        } else if (resource.kind == Kind::Image) {
            AmdGpu::Image sharp{};
            std::memcpy(&sharp, dwords.data(), sizeof(sharp));
            const bool storage = GcnV2::Spirv::IsStorageImageUsage(resource);
            const bool arrayed = (resource.usage & GcnV2::Plan::UsageArray) != 0;
            const bool null = !sharp || !sharp.Valid();
            size_t match = num_images;
            for (size_t i = 0; i < num_images; ++i) {
                const auto& old = info.images[i];
                if (old.is_written != storage) {
                    continue;
                }
                AmdGpu::Image old_sharp = old.GetSharp(info);
                if (null) {
                    if (old_sharp.Address() != 0) {
                        continue;
                    }
                } else {
                    // The module declares the view type of the instruction's array bit; the
                    // old view was made with the old analysis's.
                    if (sharp.GetViewType(arrayed) != sharp.GetViewType(old.is_array)) {
                        continue;
                    }
                    AmdGpu::Image as_old = sharp;
                    if (old.post_op == Shader::SharpFetchPostOp::ConvertCubeTo2DArray) {
                        as_old.type = u64(AmdGpu::ImageType::Color2DArray);
                        as_old.depth = (as_old.depth + 1) * 6 - 1;
                    }
                    if (std::memcmp(&as_old, &old_sharp, sizeof(sharp)) != 0) {
                        continue;
                    }
                }
                match = i;
                break;
            }
            if (match == num_images) {
                return refuse("image_mismatch");
            }
            add_image(resource.slot, writes[num_buffers + match]);
        } else {
            Gcn::Sampler raw{};
            std::memcpy(&raw, dwords.data(), sizeof(raw));
            raw = GcnV2::Plan::ApplySamplerEdits(raw, resource.sampler_edits);
            size_t match = info.samplers.size();
            for (size_t i = 0; i < info.samplers.size(); ++i) {
                const AmdGpu::Sampler old = info.samplers[i].GetSharp(info);
                static_assert(sizeof(old) == sizeof(raw));
                if (std::memcmp(&old, &raw, sizeof(raw)) == 0) {
                    match = i;
                    break;
                }
            }
            if (match == info.samplers.size()) {
                return refuse("sampler_mismatch");
            }
            add_image(resource.slot, writes[num_buffers + num_images + match]);
        }
    }

    // Constant tables (S_LOAD through a user-data pointer): one snapshot per pointer, long
    // enough for the furthest read, taken now as the old SRT walker's.
    for (const auto& resource : variant->plan.resources) {
        if (resource.kind != Kind::Constant) {
            continue;
        }
        const u32 binding = ConstantBinding(resource.root);
        if (!variant->Declares(binding) ||
            std::ranges::any_of(bound.writes, [&](const auto& w) { return w.dstBinding == binding; })) {
            continue;
        }
        u32 size = 0;
        for (const auto& other : variant->plan.resources) {
            if (other.kind == Kind::Constant && other.root == resource.root) {
                size = std::max(size, (other.offset + other.dwords * u32(sizeof(u32)) + 3u) & ~3u);
            }
        }
        VAddr address = 0;
        if (resource.root + 1 < flat.size()) {
            address = (u64(flat[resource.root]) | (u64(flat[resource.root + 1]) << 32)) & AddressMask;
        }
        const auto [mapped, offset] = stream.Map(size, alignment);
        if (mapped == nullptr) {
            return refuse("stream_full");
        }
        ReadGuest(address, {reinterpret_cast<u32*>(mapped), size / sizeof(u32)});
        stream.Commit();
        add_buffer(binding, {stream.Handle(), offset, size});
    }
    if (bound.writes.size() != variant->bindings.size()) {
        return refuse("unbound_binding");
    }
    for (size_t i = 0; i < refs.size(); ++i) {
        if (refs[i].image) {
            bound.writes[i].pImageInfo = &bound.image_infos[refs[i].index];
        } else {
            bound.writes[i].pBufferInfo = &bound.buffer_infos[refs[i].index];
        }
    }
    ShaderV2::NoteBound(ShaderV2::Stage::Compute);
    return &bound;
}

} // namespace Vulkan
