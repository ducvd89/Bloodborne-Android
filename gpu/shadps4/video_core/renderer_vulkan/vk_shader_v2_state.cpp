// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: the draw state a vertex or pixel program's v2 module is built from
// (upstream render/shader_v2.cpp, on this tree's Info, RuntimeInfo and Profile).
#include "video_core/renderer_vulkan/vk_shader_v2_state.h"

#include <array>
#include <optional>

#include "common/hash.h"
#include "shader_recompiler/frontend/fetch_shader.h"
#include "shader_recompiler/info.h"
#include "shader_recompiler/profile.h"
#include "shader_recompiler/runtime_info.h"

namespace Vulkan::ShaderV2 {

bool BuildVertexStageInfo(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                          const Shader::Profile& profile,
                          const GcnV2::Spirv::VertexExportMap& exports,
                          GcnV2::Spirv::VertexStageInfo& out, std::string& reason) {
    if (info.hw_stage != Shader::HwStage::Vertex ||
        info.sw_stage != Shader::SwStage::Vertex || runtime.sw_stage != Shader::SwStage::Vertex) {
        reason = "vs_stage";
        return false;
    }
    const auto& vs = runtime.hw.vs;
    out.depth_negative_one_to_one = vs.emulate_depth_negative_one_to_one;
    out.clip_disabled = vs.clip_disable;
    out.max_viewport_width = profile.max_viewport_width;
    out.max_viewport_height = profile.max_viewport_height;
    // POS1..3 carry draw state, not program state: the same EXP target means the point size, a
    // layer or a distance depending on PA_CL_VS_OUT_CNTL. Passing the draw's map lets the
    // module export those components instead of being refused (export_target).
    out.exports = exports;
    if (profile.needs_clip_distance_emulation) {
        // A host without clip distances cannot take the built-in this module would write; the
        // old path lowers the distances to fragment inputs instead (pipeline_key
        // NeedsClipDistanceEmulation). Refusing here keeps such a module from being created at
        // all, rather than only from being paired.
        for (const auto& position : out.exports.position) {
            for (const auto& slot : position) {
                if (slot.output == GcnV2::Spirv::ExportOutput::ClipDistance) {
                    reason = "vs_clip_emulation";
                    return false;
                }
            }
        }
    }
    out.num_input_vgprs = runtime.props.num_input_vgprs;
    if (out.num_input_vgprs > 3) {
        // The old prologue writes v0 and then v1..v3; a larger count would leave undefined
        // values the old module does write.
        reason = "vs_input_vgprs";
        return false;
    }
    out.step_rate_0 = runtime.sw.vs.step_rate_0;
    out.step_rate_1 = runtime.sw.vs.step_rate_1;
    // The user data SGPRs the driver uses for an indirect draw's base vertex/instance; the old
    // prologue replaces them with the Vulkan draw parameters (translate.cpp EmitPrologue).
    const auto user_data_reg = [&info](u16 sgpr_offset) -> s8 {
        static constexpr std::array StageUserDataBase{0u, 0x4cu, 0u, 0xccu, 0u, 0x14cu};
        if (sgpr_offset == 0) {
            return -1;
        }
        const u32 reg = sgpr_offset - StageUserDataBase[u32(info.hw_stage)];
        if (reg >= Shader::NUM_USER_DATA_REGS) {
            return -1;
        }
        return s8(reg);
    };
    const s8 base_vertex_sgpr = user_data_reg(runtime.sw.vs.vertex_sgpr_offset);
    const s8 base_instance_sgpr = user_data_reg(runtime.sw.vs.instance_sgpr_offset);
    const std::optional<Shader::Gcn::FetchShaderData> fetch =
        info.has_fetch_shader ? Shader::Gcn::ParseFetchShader(info) : std::nullopt;
    if (info.has_fetch_shader && !fetch) {
        reason = "fetch_parse";
        return false;
    }
    if (fetch) {
        // The old prologue asserts when the fetch shader adds a base vertex/instance from a
        // different SGPR; such a draw has no equivalent prologue value, so it is refused.
        if (base_vertex_sgpr != -1 && fetch->vertex_offset_sgpr != -1 &&
            fetch->vertex_offset_sgpr != base_vertex_sgpr) {
            reason = "fetch_base_vertex";
            return false;
        }
        if (base_instance_sgpr != -1 && fetch->instance_offset_sgpr != -1 &&
            fetch->instance_offset_sgpr != base_instance_sgpr) {
            reason = "fetch_base_instance";
            return false;
        }
        for (const auto& attrib : fetch->attributes) {
            if (attrib.semantic >= 32) {
                // The old backend asserts this: the semantic is the Vulkan input location and a
                // vertex module cannot declare more than the guaranteed 32.
                reason = "vs_attr_location";
                return false;
            }
            const auto sharp = attrib.GetSharp(info);
            const auto conversion = sharp.GetNumberConversion();
            if (conversion == AmdGpu::NumberConversion::SrgbToNorm) {
                // The old backend decodes sRGB with a pow(); the v2 component conversion has no
                // such form, and an sRGB vertex attribute is not a V# number format the remap
                // produces. Refuse instead of binding a module with different values.
                reason = "vs_attr_srgb";
                return false;
            }
            for (const auto& existing : out.attributes) {
                if (existing.location == attrib.semantic &&
                    existing.number_format != sharp.GetNumberFmt()) {
                    reason = "vs_attr_type";
                    return false;
                }
            }
            out.attributes.push_back({
                .location = attrib.semantic,
                .dest_vgpr = attrib.dest_vgpr,
                .number_format = sharp.GetNumberFmt(),
                .number_conversion = conversion,
                .swizzle = sharp.DstSelect(),
            });
        }
    }
    out.subtract_base_vertex =
        base_vertex_sgpr != -1 && (!fetch || fetch->vertex_offset_sgpr == -1);
    out.subtract_base_instance =
        base_instance_sgpr != -1 && (!fetch || fetch->instance_offset_sgpr == -1);
    out.base_vertex_sgpr = base_vertex_sgpr != -1 ? u32(base_vertex_sgpr) : GcnV2::Spirv::VertexStageInfo::NoSgpr;
    out.base_instance_sgpr =
        base_instance_sgpr != -1 ? u32(base_instance_sgpr) : GcnV2::Spirv::VertexStageInfo::NoSgpr;
    reason.clear();
    return true;
}

u64 VertexStageHash(const GcnV2::Spirv::VertexStageInfo& info) {
    u64 hash = info.attributes.size();
    for (const auto& attribute : info.attributes) {
        hash = HashCombine(
            hash, u64(attribute.location) | (u64(attribute.dest_vgpr) << 8) |
                      (u64(u32(attribute.number_format)) << 16) |
                      (u64(u32(attribute.number_conversion)) << 24) |
                      (u64(u32(attribute.swizzle.array[0])) << 32) |
                      (u64(u32(attribute.swizzle.array[1])) << 40) |
                      (u64(u32(attribute.swizzle.array[2])) << 48) |
                      (u64(u32(attribute.swizzle.array[3])) << 56));
    }
    hash = HashCombine(hash, u64(info.num_input_vgprs) | (u64(info.step_rate_0) << 32));
    hash = HashCombine(hash, u64(info.step_rate_1) | (u64(info.depth_negative_one_to_one) << 32) |
                                 (u64(info.clip_disabled) << 33) |
                                 (u64(info.subtract_base_vertex) << 34) |
                                 (u64(info.subtract_base_instance) << 35));
    hash = HashCombine(hash, u64(info.base_vertex_sgpr));
    hash = HashCombine(hash, u64(info.base_instance_sgpr));
    hash = HashCombine(hash, u64(info.max_viewport_width) | (u64(info.max_viewport_height) << 32));
    for (const auto& vector : info.exports.position) {
        for (const auto& slot : vector) {
            hash = HashCombine(hash, u64(u32(slot.output)) | (u64(slot.index) << 8));
        }
    }
    return hash;
}

bool BuildFragmentStageInfo(const Shader::Info& info, const Shader::RuntimeInfo& runtime,
                            const Shader::Profile& profile,
                            GcnV2::Spirv::FragmentStageInfo& out, std::string& reason) {
    if (info.hw_stage != Shader::HwStage::Fragment) {
        reason = "fs_stage";
        return false;
    }
    const auto& fs = runtime.hw.fs;
    if (fs.addr_flags.pos_fixed_pt_ena) {
        // The old prologue writes nothing for the fixed-point position slot either: a program
        // that reads it reads an uninitialized VGPR. Keep such pairs on the old path rather than
        // guess a value the old module does not compute.
        reason = "fs_pos_fixed";
        return false;
    }
    const auto& addr = fs.addr_flags;
    out.persp_sample = addr.persp_sample_ena != 0;
    out.persp_center = addr.persp_center_ena != 0;
    out.persp_centroid = addr.persp_centroid_ena != 0;
    out.persp_pull_model = addr.persp_pull_model_ena != 0;
    out.linear_sample = addr.linear_sample_ena != 0;
    out.linear_center = addr.linear_center_ena != 0;
    out.linear_centroid = addr.linear_centroid_ena != 0;
    out.line_stipple = addr.line_stipple_tex_ena != 0;
    out.pos_x = addr.pos_x_float_ena != 0;
    out.pos_y = addr.pos_y_float_ena != 0;
    out.pos_z = addr.pos_z_float_ena != 0;
    out.pos_w = addr.pos_w_float_ena != 0;
    out.front_face = addr.front_face_ena != 0;
    out.ancillary = addr.ancillary_ena != 0;
    out.sample_coverage = addr.sample_coverage_ena != 0;
    const auto& en = fs.en_flags;
    out.en_pos_x = en.pos_x_float_ena != 0;
    out.en_pos_y = en.pos_y_float_ena != 0;
    out.en_pos_z = en.pos_z_float_ena != 0;
    out.en_pos_w = en.pos_w_float_ena != 0;
    out.en_front_face = en.front_face_ena != 0;
    out.en_ancillary = en.ancillary_ena != 0;
    out.en_sample_coverage = en.sample_coverage_ena != 0;
    out.front_face_all_bits = fs.front_face_all_bits;
    out.num_samples = fs.num_samples;
    out.num_inputs = fs.num_inputs;
    for (u32 i = 0; i < out.inputs.size(); ++i) {
        const auto& input = fs.inputs[i];
        // The location the old module declares the interpolant at is SPI_PS_INPUT_CNTL's
        // OFFSET, not the slot number (backend/spirv/spirv_emit_context.cpp).
        out.inputs[i].location = input.param_index;
        out.inputs[i].default_value = input.default_value;
        out.inputs[i].is_default = input.IsDefault();
        out.inputs[i].is_flat = input.is_flat;
        out.inputs[i].is_passthrough = input.IsPassthrough();
    }
    // What the old module does on this host (spirv_emit_context.cpp).
    out.barycentrics = profile.supports_amd_shader_explicit_vertex_parameter
                           ? GcnV2::Spirv::BarycentricMode::Amd
                       : profile.supports_fragment_shader_barycentric
                           ? GcnV2::Spirv::BarycentricMode::Khr
                           : GcnV2::Spirv::BarycentricMode::None;
    out.manual_interpolation = profile.needs_manual_interpolation;
    out.dual_source_blending = fs.dual_source_blending;
    out.clip_distance_emulation = fs.clip_distance_emulation;
    reason.clear();
    return true;
}

u64 FragmentStageHash(const GcnV2::Spirv::FragmentStageInfo& info) {
    const auto combine = [](u64 hash, bool value) { return HashCombine(hash, u64(value)); };
    u64 hash = 0;
    hash = combine(hash, info.persp_sample);
    hash = combine(hash, info.persp_center);
    hash = combine(hash, info.persp_centroid);
    hash = combine(hash, info.persp_pull_model);
    hash = combine(hash, info.linear_sample);
    hash = combine(hash, info.linear_center);
    hash = combine(hash, info.linear_centroid);
    hash = combine(hash, info.line_stipple);
    hash = combine(hash, info.pos_x);
    hash = combine(hash, info.pos_y);
    hash = combine(hash, info.pos_z);
    hash = combine(hash, info.pos_w);
    hash = combine(hash, info.front_face);
    hash = combine(hash, info.ancillary);
    hash = combine(hash, info.sample_coverage);
    hash = combine(hash, info.en_pos_x);
    hash = combine(hash, info.en_pos_y);
    hash = combine(hash, info.en_pos_z);
    hash = combine(hash, info.en_pos_w);
    hash = combine(hash, info.en_front_face);
    hash = combine(hash, info.en_ancillary);
    hash = combine(hash, info.en_sample_coverage);
    hash = combine(hash, info.front_face_all_bits);
    hash = HashCombine(hash, u64(info.barycentrics));
    hash = combine(hash, info.manual_interpolation);
    hash = combine(hash, info.dual_source_blending);
    hash = combine(hash, info.clip_distance_emulation);
    hash = HashCombine(hash, u64(info.num_samples) | (u64(info.num_inputs) << 32));
    for (const auto& input : info.inputs) {
        hash = HashCombine(hash, u64(input.location) | (u64(input.default_value) << 8) |
                                     (u64(input.is_default) << 16) |
                                     (u64(input.is_flat) << 17) |
                                     (u64(input.is_passthrough) << 18));
    }
    return hash;
}

} // namespace Vulkan::ShaderV2
