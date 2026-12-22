// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport shader ABI v2, bindless (BB_V2_BINDLESS=1): the global sampled-image and sampler arrays
// live in set 1, and the per-draw indices are a block of the push constants that follows
// Shader::PushData. A Vulkan sampled-image array holds one SPIR-V image type, so there is one
// array per (dimension, arrayed, depth, sampled type) class: plain 2D, 2D array (cubes are 2D
// arrays), depth compare 2D, and the integer/1-D/3-D forms BB_V2_BINDLESS_ALL (default 1) admits.
// A program that needs more indices falls back to the per-slot descriptors.
#pragma once

#include <array>

#include "common/types.h"

namespace Shader::AbiV2 {

inline constexpr u32 BindlessSet = 1;

/// Set-1 bindings: the sampled-image arrays and the sampler array. A binding is not an array
/// ordinal: the module picks the array from the plan's image type and the binder from the same.
/// Bindings 0, 2, 3 and 4 are the step-1 array kinds and keep their numbers.
inline constexpr u32 BindlessImageBinding2D = 0;
inline constexpr u32 BindlessSamplerBinding = 1;
inline constexpr u32 BindlessImageBinding2DArray = 2;
inline constexpr u32 BindlessImageBindingDepth2D = 3;
inline constexpr u32 BindlessImageBindingDepth2DArray = 4;

/// The image type an element of the array has: the SPIR-V type of one class of plan images.
/// The first four are the step-1 bindings; the rest are the classes BB_V2_BINDLESS_ALL adds.
enum class BindlessImageKind : u32 {
    Plain2D = 0,     ///< float, 2-D, non-arrayed (the ABI default)
    Array2D = 1,     ///< float, 2-D arrayed (cubes are this view)
    Depth2D = 2,     ///< float depth compare, 2-D
    Depth2DArray = 3,///< float depth compare, 2-D arrayed
    UInt2D = 4,
    UInt2DArray = 5,
    SInt2D = 6,
    SInt2DArray = 7,
    Float1D = 8,
    Float1DArray = 9,
    UInt1D = 10,
    UInt1DArray = 11,
    SInt1D = 12,
    SInt1DArray = 13,
    Float3D = 14,
    UInt3D = 15,
    SInt3D = 16,
    Count = 17,
};

inline constexpr u32 BindlessImageKindCount = u32(BindlessImageKind::Count);

[[nodiscard]] constexpr u32 BindlessImageBinding(BindlessImageKind kind) noexcept {
    constexpr std::array<u32, BindlessImageKindCount> bindings{
        BindlessImageBinding2D,      BindlessImageBinding2DArray,
        BindlessImageBindingDepth2D, BindlessImageBindingDepth2DArray,
        5,                           6,
        7,                           8,
        9,                           10,
        11,                          12,
        13,                          14,
        15,                          16,
        17};
    return bindings[u32(kind)];
}

/// The array sizes. The device limits are checked in Instance before the mode is enabled. The
/// step-1 kinds keep their step-1 sizes; the extended classes are sized by what the games bind
/// (the 2-D integer forms can hold a scene's textures, the 1-D/3-D forms are rarer).
inline constexpr std::array<u32, BindlessImageKindCount> BindlessImageCapacity{
    4096, // Plain2D
    1024, // Array2D
    512,  // Depth2D
    256,  // Depth2DArray
    1024, // UInt2D
    512,  // UInt2DArray
    1024, // SInt2D
    512,  // SInt2DArray
    256,  // Float1D
    256,  // Float1DArray
    256,  // UInt1D
    128,  // UInt1DArray
    256,  // SInt1D
    128,  // SInt1DArray
    512,  // Float3D
    256,  // UInt3D
    256,  // SInt3D
};
inline constexpr u32 BindlessImageCapacityTotal = [] {
    u32 total = 0;
    for (const u32 capacity : BindlessImageCapacity) {
        total += capacity;
    }
    return total;
}();
inline constexpr u32 BindlessSamplerCapacity = 1024;

/// Per-stage indices in the push block. image_count * 4 + sampler_count * 4 must fit after
/// Shader::PushData (128 bytes) in the device's maxPushConstantsSize (256 on RADV/NVIDIA). The
/// image indices are one dense ordinal over all images of the plan (whatever their array), so
/// the binder and the module agree without encoding the kind in the push block.
inline constexpr u32 BindlessMaxStageImages = 24;
inline constexpr u32 BindlessMaxStageSamplers = 8;

/// The second push block (the mod injection's starts at the same offset; a bindless pipeline
/// never carries both: the injection and bindless are mutually exclusive).
inline constexpr u32 BindlessPushOffset = 128;
inline constexpr u32 BindlessSamplerOffset =
    BindlessPushOffset + BindlessMaxStageImages * u32(sizeof(u32));

struct BindlessPushData {
    /// Index into the set-1 image array of the resource's kind, by the dense ordinal of the
    /// plan's images.
    std::array<u32, BindlessMaxStageImages> image{};
    /// Index into the set-1 sampler array, by the dense ordinal of the plan's samplers.
    std::array<u32, BindlessMaxStageSamplers> sampler{};
};

static_assert(BindlessPushOffset + sizeof(BindlessPushData) <= 256,
              "the bindless push block must fit the 256-byte push constant limit");

} // namespace Shader::AbiV2
