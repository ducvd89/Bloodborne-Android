// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later

#include "video_core/renderer_vulkan/vk_shader_v2_compute.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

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

/// A guest table the module reads through a user-data pointer, and how much of it.
struct Table {
    u32 root;
    u32 bytes;
};

/// The tables of a plan: its S_LOADs, and the descriptors that live in one (the module reads a
/// V#'s stride there). One entry per pointer, long enough for the furthest word.
std::vector<Table> TablesOf(const GcnV2::Plan::Plan& plan) {
    std::vector<Table> out;
    const auto add = [&](u32 root, u32 bytes) {
        bytes = (bytes + 3u) & ~3u;
        const auto at = std::ranges::find(out, root, &Table::root);
        if (at == out.end()) {
            out.push_back({root, bytes});
        } else {
            at->bytes = std::max(at->bytes, bytes);
        }
    };
    for (const auto& resource : plan.resources) {
        if (resource.kind == Kind::Constant) {
            add(resource.root, resource.offset + resource.dwords * u32(sizeof(u32)));
            continue;
        }
        for (u32 i = 0; i < resource.dwords && i < resource.sources.size(); ++i) {
            if (resource.sources[i].table) {
                add(resource.sources[i].root, resource.sources[i].offset + u32(sizeof(u32)));
            }
        }
    }
    return out;
}

/// BB_SHADER_V2_SPIRV_DUMP=<dir> (as upstream's): every module as v2 wrote it, for spirv-val on a
/// host (the device build has no SPIRV-Tools), and its GCN program beside it.
void Dump(u64 pgm_hash, u64 key, std::span<const u32> spirv, std::span<const u32> code) {
    static const char* const dir = std::getenv("BB_SHADER_V2_SPIRV_DUMP");
    if (dir == nullptr || dir[0] == '\0') {
        return;
    }
    const auto write = [](const std::string& path, std::span<const u32> words) {
        if (FILE* file = std::fopen(path.c_str(), "wb")) {
            std::fwrite(words.data(), sizeof(u32), words.size(), file);
            std::fclose(file);
        }
    };
    write(fmt::format("{}/v2_{:016x}_{:016x}.spv", dir, pgm_hash, key), spirv);
    write(fmt::format("{}/v2_{:016x}.gcn", dir, pgm_hash), code);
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

/// The binding a pipeline gives `binding`: its place among the module's own, from 0. v2 numbers the
/// constant tables from 16384 and the user data 65535, and drivers keep an entry per number up to
/// the highest one. Turnip hashes those entries with a 16-bit counter: at 65535 (65536 entries)
/// vkCreatePipelineLayout never returned.
u32 DenseBinding(std::span<const u32> bindings, u32 binding) {
    return u32(std::ranges::lower_bound(bindings, binding) - bindings.begin());
}

/// Renumbers the module's Binding decorations with DenseBinding.
void MakeBindingsDense(std::span<u32> spirv, std::span<const u32> bindings) {
    constexpr u32 OpDecorate = 71, DecorationBinding = 33;
    for (size_t at = 5; at < spirv.size();) {
        const u32 words = spirv[at] >> 16;
        if (words == 0 || at + words > spirv.size()) {
            break;
        }
        if ((spirv[at] & 0xffff) == OpDecorate && words >= 4 &&
            spirv[at + 2] == DecorationBinding) {
            spirv[at + 3] = DenseBinding(bindings, spirv[at + 3]);
        }
        at += words;
    }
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
    std::vector<Table> tables; ///< the guest tables it reads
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
        std::array<u32, 8> dwords{};
        if (resource.dwords != 4 || !Resolve(resource, flat, dwords)) {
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
        std::string detail;
        if (!GcnV2::BuildProgramPlan(code, program->plan, program->reason, detail,
                                     GcnV2::Spirv::Stage::Compute, nullptr)) {
            if (program->reason.empty()) {
                program->reason = "translate";
            }
        } else {
            program->reason = BindablePlan(program->plan);
            if (program->reason.empty() && program->plan.shared_uses != 0 &&
                compute.lds_size == 0) {
                program->reason = "compute_lds";
            }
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

    // The formats the module bakes in, from the V#s this dispatch binds (upstream's FormatSalt and
    // TableFormatsState).
    for (const auto& resource : program->plan.resources) {
        if (resource.kind != Kind::Buffer ||
            (resource.usage & GcnV2::Plan::UsageFormatted) == 0) {
            continue;
        }
        Gcn::Buffer sharp{};
        if (!fetch(resource, sharp)) {
            return refuse("format_unknown");
        }
        const auto format = GcnV2::Plan::FormatOfSharp(sharp);
        u64 word = u64(resource.slot) | (u64(format.data_format) << 32) |
                   (u64(format.num_format) << 40) | (u64(format.num_conversion) << 48);
        key = HashCombine(key, word);
        word = 0;
        for (const auto component : format.swizzle.array) {
            word = (word << 8) | u64(component);
        }
        key = HashCombine(key, word);
    }

    auto& variant = variants[key];
    if (!variant) {
        variant = std::make_unique<Variant>();
        std::string reason;
        auto translation = translate();
        if (!translation.ok) {
            reason = translation.reason.empty() ? "translate" : translation.reason;
            if (!translation.detail.empty()) {
                std::printf("GPU: shader v2 compute: program %016llx: %s: %s\n",
                            (unsigned long long)info.pgm_hash, reason.c_str(),
                            translation.detail.c_str());
            }
        } else {
            Dump(info.pgm_hash, key, translation.spirv, code);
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
                case Kind::Constant: // the table's snapshot, at the S_LOAD's own slot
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
            variant->tables = TablesOf(variant->plan);
            std::erase_if(variant->tables, [&](const Table& table) {
                return !variant->Declares(ConstantBinding(table.root)) &&
                       std::ranges::none_of(variant->plan.resources, [&](const auto& resource) {
                           return resource.kind == Kind::Constant && resource.root == table.root &&
                                  variant->Declares(resource.slot);
                       });
            });
            for (const auto& table : variant->tables) {
                add(ConstantBinding(table.root), vk::DescriptorType::eStorageBuffer);
            }
            if (layout.size() != variant->bindings.size()) {
                // A placeholder for a descriptor the plan could not follow: nothing to bind.
                reason = "unknown_binding";
                for (const u32 binding : variant->bindings) {
                    if (std::ranges::none_of(layout, [&](const auto& b) { return b.binding == binding; })) {
                        reason += "_" + std::to_string(binding);
                    }
                }
            } else {
                MakeBindingsDense(translation.spirv, variant->bindings);
                for (auto& entry : layout) {
                    entry.binding = DenseBinding(variant->bindings, entry.binding);
                }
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

    std::vector<std::pair<size_t, std::array<u32, 8>>> table_sharps; ///< plan index, V# words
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
            if (resource.kind == Kind::Buffer && !variant->tables.empty()) {
                table_sharps.emplace_back(&resource - variant->plan.resources.data(), dwords);
            }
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

    // Tables behind a user-data pointer: one snapshot per pointer, taken now as the old SRT
    // walker's.
    for (const auto& table : variant->tables) {
        VAddr address = 0;
        if (table.root + 1 < flat.size()) {
            address = (u64(flat[table.root]) | (u64(flat[table.root + 1]) << 32)) & AddressMask;
        }
        const auto [mapped, offset] = stream.Map(table.bytes, alignment);
        if (mapped == nullptr) {
            return refuse("stream_full");
        }
        const std::span<u32> words{reinterpret_cast<u32*>(mapped), table.bytes / sizeof(u32)};
        ReadGuest(address, words);
        // The V# words the bindings above were matched with, should the game have rewritten the
        // table since: a buffer is never read with another one's stride.
        for (const auto& [slot, dwords] : table_sharps) {
            const auto& resource = variant->plan.resources[slot];
            for (u32 i = 0; i < resource.dwords; ++i) {
                const auto& source = resource.sources[i];
                if (source.table && source.root == table.root) {
                    words[source.offset / sizeof(u32)] = dwords[i];
                }
            }
        }
        stream.Commit();
        const vk::DescriptorBufferInfo snapshot{stream.Handle(), offset, table.bytes};
        if (variant->Declares(ConstantBinding(table.root))) {
            add_buffer(ConstantBinding(table.root), snapshot);
        }
        for (const auto& resource : variant->plan.resources) {
            if (resource.kind == Kind::Constant && resource.root == table.root &&
                variant->Declares(resource.slot)) {
                add_buffer(resource.slot, snapshot);
            }
        }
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
        bound.writes[i].dstBinding = DenseBinding(variant->bindings, bound.writes[i].dstBinding);
    }
    ShaderV2::NoteBound(ShaderV2::Stage::Compute);
    return &bound;
}

} // namespace Vulkan
