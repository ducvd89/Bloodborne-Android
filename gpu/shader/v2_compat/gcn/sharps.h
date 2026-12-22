// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: the resource descriptors.
#pragma once

#include <cstring>

#include "gcn/formats.h"
#include "video_core/amdgpu/resource.h"

namespace Gcn {
using AmdGpu::AnisoRatio;
using AmdGpu::Buffer;
using AmdGpu::Filter;
using AmdGpu::BorderColor;
using AmdGpu::ClampMode;
using AmdGpu::DepthCompare;
using AmdGpu::FilterMode;
using AmdGpu::MipFilter;

// Upstream's S# (plain bit fields, which gpu/shader/v2 edits; AmdGpu::Sampler's BitField members
// cannot be assigned). The same 16 bytes: convert with std::bit_cast / memcpy.
/// S#: a sampler.
struct Sampler {
    ClampMode clamp_x : 3;
    ClampMode clamp_y : 3;
    ClampMode clamp_z : 3;
    AnisoRatio max_aniso : 3;
    DepthCompare depth_compare_func : 3;
    u64 force_unnormalized : 1;
    u64 aniso_threshold : 3;
    u64 mc_coord_trunc : 1;
    u64 force_degamma : 1;
    u64 aniso_bias : 6;
    u64 trunc_coord : 1;
    u64 disable_cube_wrap : 1;
    FilterMode filter_mode : 2;
    u64 : 1;
    u64 min_lod : 12;
    u64 max_lod : 12;
    u64 perf_mip : 4;
    u64 perf_z : 4;

    u64 lod_bias : 14;
    u64 lod_bias_sec : 6;
    Filter xy_mag_filter : 2;
    Filter xy_min_filter : 2;
    u64 z_filter : 2;
    MipFilter mip_filter : 2;
    u64 mip_point_preclamp : 1;
    u64 disable_lsb_ceil : 1;
    u64 : 2;
    u64 border_color_ptr : 12;
    u64 : 18;
    BorderColor border_color_type : 2;

    explicit operator bool() const noexcept {
        u64 raw[2];
        std::memcpy(raw, this, sizeof(raw));
        return raw[0] != 0 || raw[1] != 0;
    }
    bool Valid() const {
        return true;
    }
    bool operator==(const Sampler& other) const noexcept {
        return std::memcmp(this, &other, sizeof(Sampler)) == 0;
    }

    /// Signed 6.8 fixed point.
    float LodBias() const noexcept {
        return float(s16(u16(lod_bias << 2)) >> 2) / 256.0f;
    }
    /// Unsigned 4.8 fixed point.
    float MinLod() const noexcept {
        return float(min_lod) / 256.0f;
    }
    float MaxLod() const noexcept {
        return float(max_lod) / 256.0f;
    }
    float MaxAniso() const {
        // 3 bits, 0..4 valid: a stale S# read ahead (draw preparation) may hold 5..7; clamped
        // like the hardware's 16x cap instead of ending the session.
        const u32 ratio = std::min(u32(max_aniso), u32(AnisoRatio::Sixteen));
        return float(1u << ratio);
    }
};
static_assert(sizeof(Sampler) == 16);
static_assert(sizeof(Sampler) == sizeof(AmdGpu::Sampler));
} // namespace Gcn
