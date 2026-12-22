// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, run time: what BB_SHADER_V2=on shares between the stages that bind v2
// modules. The switches, the check of a module against the device and the counters.
//
// BB_SHADER_V2=on             opt-in (default off); every refusal keeps the old pipeline.
// BB_SHADER_V2_COMPUTE=0      dispatches stay on the old translator.
// BB_SHADER_V2_ALLOW=h,h,...  only these programs (hex program hashes) may use v2.
// BB_SHADER_V2_DENY=h,h,...   these programs never do.
#pragma once

#include <span>
#include <string>

#include "common/types.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace Vulkan {
class Instance;
}

namespace Vulkan::ShaderV2 {

enum class Stage : u32 { Compute, Count };

/// True when dispatches are to be tried with v2. Logs once when BB_SHADER_V2=on cannot be
/// honoured on this device.
[[nodiscard]] bool ComputeOn(const Instance& instance);

/// The BB_SHADER_V2_ALLOW / _DENY lists.
[[nodiscard]] bool Allowed(u64 pgm_hash);

/// False with `reason` when the module declares a capability the device did not enable (or one
/// this check does not know).
[[nodiscard]] bool CapabilitiesSupported(const Instance& instance, vk::ShaderStageFlagBits stage,
                                         std::span<const u32> spirv, std::string& reason);

/// One program variant was built (`reason` empty) or refused. A refusal prints one line.
void NoteProgram(Stage stage, u64 pgm_hash, const std::string& reason);
/// A draw or dispatch of an accepted variant that still ran on the old pipeline.
void NoteFallback(Stage stage, const std::string& reason);
/// A draw or dispatch ran on v2.
void NoteBound(Stage stage);

} // namespace Vulkan::ShaderV2
