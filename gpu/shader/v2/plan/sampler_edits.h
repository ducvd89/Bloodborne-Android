// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the S# dword 0 rewrites the planner recognizes (trace.cpp) as a pure
// S# -> S# function. The temporary ABI binds a sampler object by plan slot and never reads the
// descriptor; the future draw-time binder applies these edits to the S# it reads from memory.
#pragma once

#include <cstring>

#include "common/types.h"
#include "gcn/sharps.h"
#include "shader/v2/plan/trace.h"

namespace GcnV2::Plan {

/// The sampler the four-sample gather-LZ lowering must be bound with. The lowering emits
/// normalized coordinates at the centres of the four texels with an explicit Lod 0, so each
/// sample must select exactly the texel it names: point xy filters (the centre is a rounded
/// float quotient, so a linear tap can pick up a small neighbour weight and a linear depth
/// compare blends four 0/1 results; point makes the selection exact), max aniso 1, min_lod 0
/// (a higher floor would clamp the explicit Lod up) and no LOD bias (Vulkan applies mipLodBias
/// to implicit LOD only, but the binder must also not add the upscaler's extra LOD bias to this
/// clone). force_unnormalized is cleared so the emitted normalized coordinates are read as
/// normalized.
/// That clear does NOT repair the coordinate path: the shader scales the incoming VADDR by the
/// extent unless the *instruction* carries UNRM, so an S# with force_unnormalized set on a
/// non-UNRM use is already mis-scaled (resource_patching_pass.cpp reads the S# bit at
/// translation time; this ABI does not). The binder must refuse such a draw, see plan.h.
/// Clamp modes, border colour and the depth compare stay: they define the gather's edge and
/// compare behaviour.
[[nodiscard]] inline Gcn::Sampler GatherLevelZeroSampler(Gcn::Sampler sharp) noexcept {
    sharp.max_aniso = Gcn::AnisoRatio::One;
    sharp.force_unnormalized = 0;
    sharp.min_lod = 0;
    sharp.lod_bias = 0;
    sharp.lod_bias_sec = 0;
    sharp.xy_mag_filter = Gcn::Filter::Point;
    sharp.xy_min_filter = Gcn::Filter::Point;
    return sharp;
}

/// Applies the recognized masks in a fixed order. ClampLastTexel is the `s_and 0xfffffe00`
/// followed by `s_or 0x12` form, so it clears the clamp field and sets x/y to the last texel and
/// z to wrap, exactly as SamplerResource::GetSharp does at draw time. The clear-aniso mask also
/// clears the ratio, so it must run after the clamp edits.
///
/// AnisoOffAtLod0 is only the mask of the old frontend's DisableAnisoIfSingleLod: that post-op
/// applies it when the T# (dword 3, LOD bits) names a single mip. This S#-only function cannot
/// see the T#, so the caller must check that condition before binding the edited S#.
[[nodiscard]] inline u32 ApplySamplerEdits(u32 dword0, u32 edits) noexcept {
    if ((edits & SamplerEditAnisoOffAtLod0) != 0) {
        dword0 &= 0xfffff1ffu;
    }
    if ((edits & SamplerEditClampWrap) != 0) {
        dword0 &= 0xfffffe00u;
    }
    if ((edits & SamplerEditClampLastTexel) != 0) {
        dword0 = (dword0 & 0xfffffe00u) | 0x12u;
    }
    if ((edits & SamplerEditClearAniso) != 0) {
        dword0 &= 0xfff8f1ffu;
    }
    return dword0;
}

/// The whole S# with only dword 0 rewritten; the other three dwords are returned unchanged.
[[nodiscard]] inline Gcn::Sampler ApplySamplerEdits(Gcn::Sampler sharp, u32 edits) noexcept {
    u64 low = 0;
    static_assert(sizeof(low) <= sizeof(sharp));
    std::memcpy(&low, &sharp, sizeof(low));
    low = (low & 0xffffffff00000000ull) | ApplySamplerEdits(u32(low), edits);
    std::memcpy(&sharp, &low, sizeof(low));
    return sharp;
}

} // namespace GcnV2::Plan
