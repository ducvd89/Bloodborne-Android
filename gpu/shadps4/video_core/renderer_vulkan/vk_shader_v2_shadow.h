// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 8: the shadow hook. With BB_SHADER_V2=shadow every program the
// game actually compiles is also run through the v2 translator and SPIR-V generator with the
// draw's real POS1..3 map; the module is validated and discarded. The old path stays in charge:
// no descriptor, key or cache depends on the shadow result. Off by default; the cost is paid
// only when the switch is set.
//
// This tree has the shadow mode only: binding v2 modules for drawing (upstream's "on" and
// "verify") is not ported, and those values act as off with one log line.
#pragma once

#include <span>
#include <string>

#include "common/types.h"
#include "shader/v2/spirv/spirv.h"
#include "shader_recompiler/runtime_info.h"

namespace Vulkan::ShaderV2Shadow {

/// BB_SHADER_V2=shadow (any other value, or unset: off; a value other than "", "0" and "off"
/// is reported once).
[[nodiscard]] bool Enabled();

/// What the device offers a v2 (wave64) module, printed with the first shadow result.
struct DeviceInfo {
    u32 min_subgroup_size = 0;
    u32 max_subgroup_size = 0;
    bool vertex_size64 = false;   ///< a subgroup of 64 can be required of a vertex stage
    bool fragment_size64 = false; ///< ... of a fragment stage
    bool vertex_subgroup_ops = false;   ///< supportedStages has the vertex stage
    bool fragment_subgroup_ops = false; ///< ... the fragment stage
};

/// The POS1..POS3 map as BuildRuntimeInfo filled it from PA_CL_VS_OUT_CNTL. GCN-only flags
/// (edge, kill, cut) have no Vulkan output and become None.
[[nodiscard]] GcnV2::Spirv::VertexExportMap
ExportMapFromRuntimeInfo(const Shader::RuntimeInfo& runtime_info);

/// The draw state of the compiled program, from vk_shader_v2_state.h.
struct StageState {
    const GcnV2::Spirv::VertexStageInfo* vertex = nullptr;
    const GcnV2::Spirv::FragmentStageInfo* fragment = nullptr;
    u64 hash = 0;        ///< VertexStageHash / FragmentStageHash
    std::string refusal; ///< why the state could not be built; the program is then refused
};

/// Runs the v2 pipeline for `code` and counts the result. The export map comes from
/// `runtime_info` (the draw being compiled); the module is never used. Called once per
/// compiled program under BB_SHADER_V2=shadow.
void Try(u64 pgm_hash, const Shader::RuntimeInfo& runtime_info, std::span<const u32> code,
         const StageState& state, const DeviceInfo& device);

} // namespace Vulkan::ShaderV2Shadow
