// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: what a program says about its role in a frame, read from the SSA IR for
// the temporal upscaler. The result depends on the program (and the stage prologue layout the
// module is keyed by) only, never on a draw's register state, so it is part of the cached module.
#pragma once

#include <array>

#include "common/types.h"

// Forward declarations only: this header rides along in the pipeline cache headers.
namespace GcnV2::Ir {
struct Program;
}
namespace GcnV2::Spirv {
enum class Stage : u8;
struct VertexStageInfo;
struct FragmentStageInfo;
} // namespace GcnV2::Spirv

namespace GcnV2::Plan {

struct Plan;

enum class VsRole : u8 {
    Unknown,        ///< no POS0 export with a w component
    Scene3D,        ///< perspective w
    Skybox,         ///< POS0.z is POS0.w: the geometry sits on the far plane
    FullscreenPass, ///< w is 1.0 and nothing but the vertex index feeds the exports
    Ui2D,           ///< w is 1.0 and vertex attributes feed the exports
};

enum class PsMaterialClass : u8 {
    Opaque,
    AlphaTest,               ///< a kill (EXP with VM) or an EXP to the null target
    TranslucentOrRefractive, ///< a screen-space sample, or the only colour target carries alpha
};

/// Slots past this are not described; callers treat them like the pre-hint behaviour.
inline constexpr u32 UpscaleHintSlots = 128;

struct UpscaleHints {
    VsRole vs_role = VsRole::Unknown;
    PsMaterialClass ps_class = PsMaterialClass::Opaque;
    /// Some image sample of the program takes its coordinates from FragCoord (a screen buffer).
    u8 screen_sampling = 0;
    std::array<u8, 5> reserved{}; ///< explicit padding: the struct is written to the cache raw
    /// Bit i, indexed by the plan slot of an Image: every sample of it takes coordinates from the
    /// interpolated varyings (SurfaceVaryingUv). Zero: FragCoord, constants or uniforms
    /// (ScreenOrLutUv), a shadow comparison, a gather or a texel load.
    std::array<u64, 2> surface_uv_mask{};
    /// The same, indexed by the plan slot of the Sampler a sample uses. A sampler shared with a
    /// non-surface use is not set: the LOD bias belongs to the S#, not to the image.
    std::array<u64, 2> sampler_surface_mask{};

    [[nodiscard]] bool SurfaceImage(u32 slot) const noexcept {
        return slot < UpscaleHintSlots && ((surface_uv_mask[slot >> 6] >> (slot & 63)) & 1) != 0;
    }
    /// True also for a slot the mask does not cover, so such a sampler keeps the old bias.
    [[nodiscard]] bool SurfaceSampler(u32 slot) const noexcept {
        return slot >= UpscaleHintSlots ||
               ((sampler_surface_mask[slot >> 6] >> (slot & 63)) & 1) != 0;
    }
    [[nodiscard]] bool operator==(const UpscaleHints&) const noexcept = default;
};

[[nodiscard]] const char* VsRoleName(VsRole role) noexcept;
[[nodiscard]] const char* PsMaterialClassName(PsMaterialClass cls) noexcept;

/// Analyzes one translated program. `vertex`/`fragment` give the prologue layout the module is
/// built for (which VGPRs are fetch attributes, which is FragCoord); without them the vertex
/// attributes are taken to start at v4 and FragCoord is not recognised.
[[nodiscard]] UpscaleHints AnalyzeUpscale(const Ir::Program& program, const Plan& plan,
                                          Spirv::Stage stage,
                                          const Spirv::VertexStageInfo* vertex = nullptr,
                                          const Spirv::FragmentStageInfo* fragment = nullptr);

} // namespace GcnV2::Plan
