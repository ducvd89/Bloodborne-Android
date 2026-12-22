// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: the draw state a vertex or pixel program's v2 module is built from.
#pragma once

#include <string>

#include "common/types.h"
#include "shader/v2/spirv/spirv.h"

namespace Shader {
struct Info;
struct Profile;
struct RuntimeInfo;
} // namespace Shader

namespace Vulkan::ShaderV2 {

/// The vertex program's fetch attributes and prologue/epilogue registers. False with `reason`
/// when a v2 module could not reproduce the old one.
[[nodiscard]] bool BuildVertexStageInfo(const Shader::Info& info,
                                        const Shader::RuntimeInfo& runtime,
                                        const Shader::Profile& profile,
                                        const GcnV2::Spirv::VertexExportMap& exports,
                                        GcnV2::Spirv::VertexStageInfo& out, std::string& reason);

/// The hash of the fields above: the v2 module of one program differs per vertex state.
[[nodiscard]] u64 VertexStageHash(const GcnV2::Spirv::VertexStageInfo& info);

/// The pixel program's SPI_PS_INPUT_* state. False with `reason` as above.
[[nodiscard]] bool BuildFragmentStageInfo(const Shader::Info& info,
                                          const Shader::RuntimeInfo& runtime,
                                          const Shader::Profile& profile,
                                          GcnV2::Spirv::FragmentStageInfo& out,
                                          std::string& reason);

[[nodiscard]] u64 FragmentStageHash(const GcnV2::Spirv::FragmentStageInfo& info);

} // namespace Vulkan::ShaderV2
