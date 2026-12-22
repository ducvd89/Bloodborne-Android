// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport shader ABI v2: the second push-constant block a mod-injected vertex module reads.
// It sits after Shader::PushData (128 bytes, the Vulkan minimum) and is declared only on a
// pipeline whose vertex stage was generated with an injection, so no other pipeline pays for it.
#pragma once

#include <array>

#include "common/types.h"

namespace Shader::AbiV2 {

inline constexpr u32 ModPushOffset = 128;
inline constexpr u32 ModParamVectors = 4; ///< vec4 params from the mod's mod.toml
/// GraphicsPipelineKey::v2_stages uses the low bits for stages; this one marks a pipeline whose
/// vertex module reads the block (the layout then declares the second push range).
inline constexpr u32 ModPushStageBit = 1u << 31;
inline constexpr u32 ModPushSize = 80;

struct ModPushData {
    /// The mod's vec4 x4, as written in [shader_inject] params.
    std::array<float, ModParamVectors * 4> params{};
    /// x: seconds since the port started (the DSL's `time`); y..w: reserved, zero.
    std::array<float, 4> clock{};
};

static_assert(sizeof(ModPushData) == 80, "the injection push block is five vec4");

} // namespace Shader::AbiV2
