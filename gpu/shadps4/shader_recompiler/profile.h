// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Shader {

struct Profile {
    u32 max_viewport_width{};
    u32 max_viewport_height{};
    u32 max_shared_memory_size{};
    u32 supported_spirv{0x00010000};
    u32 subgroup_size{};
    u32 sparse_page_shift{};
    bool support_int8{};
    bool support_int16{};
    bool support_int64{};
    bool support_float16{};
    bool support_float64{};
    bool supports_denorm_behavior_independence{};
    bool supports_rounding_mode_independence{};
    bool support_fp16_denorm_preserve{};
    bool support_fp16_denorm_flush{};
    bool support_fp16_round_to_zero{};
    bool support_fp32_denorm_preserve{};
    bool support_fp32_denorm_flush{};
    bool support_fp32_round_to_zero{};
    bool support_fp64_denorm_preserve{};
    bool support_fp64_denorm_flush{};
    bool support_fp64_round_to_zero{};
    bool support_fp16_signed_zero_inf_nan_preserve{};
    bool support_fp32_signed_zero_inf_nan_preserve{};
    bool support_fp64_signed_zero_inf_nan_preserve{};
    bool supports_image_load_store_lod{};
    bool supports_native_cube_calc{};
    bool supports_trinary_minmax{};
    bool supports_buffer_fp32_atomic_min_max{};
    bool supports_image_fp32_atomic_min_max{};
    bool supports_buffer_int64_atomics{};
    bool supports_shared_int64_atomics{};
    bool supports_workgroup_explicit_memory_layout{};
    bool supports_amd_shader_explicit_vertex_parameter{};
    bool supports_fragment_shader_barycentric{};
    bool supports_shader_subgroup_clock{};
    bool has_broken_spirv_clamp{};
    bool lower_left_origin_mode{};
    bool needs_manual_interpolation{};
    /// bbport: NVIDIA without fragment shader barycentrics (Pascal and older).
    bool needs_integer_interpolation_fix{};
    bool needs_lds_barriers{};
    bool needs_buffer_offsets{};
    bool needs_unorm_fixup{};
    bool needs_clip_distance_emulation{};
    bool supports_shader_stencil_export{};
    /// bbport BB_LAYER_MEMORY: guest buffers of IsPagedBuffer size go through the page table.
    bool paged_buffers{};
    /// bbport: the game's buffer copy compute shader (its GCN program hash, from the game's profile;
    /// 0 = none): its paged stores go through to the game's memory as well.
    u64 buffer_copy_shader_hash{};
    /// bbport: the output's aspect ratio is not 16:9 (BbDisplay): vertex shaders snap the UI's
    /// full-screen fills to the output's corners (EmitUiEdgeStretch, push constant motion_param).
    bool ui_edge_stretch{};
    /// bbport BB_FS_CONTRACT (default on): fragment shaders that do not write depth leave their
    /// float arithmetic undecorated, so the driver may fuse a multiply and an add into one FMA
    /// (NoContraction forbade it: more instructions and registers on Adreno). Vertex shaders and
    /// depth-writing fragment shaders stay exact: positions and depth must match between passes.
    bool fragment_contraction{};
    /// bbport BB_UBO=1 (off by default: slower on Turnip; where the device allows it): guest buffers a shader only reads
    /// with scalar constant loads are uniform buffers (64 KiB arrays of dwords) instead of
    /// storage buffers. Adreno's compiler can load uniform ranges into its constant registers;
    /// storage buffer reads take the memory path (more instructions, registers and bandwidth).
    bool uniform_constant_buffers{};

    bool operator==(const Profile&) const = default;
};

} // namespace Shader
