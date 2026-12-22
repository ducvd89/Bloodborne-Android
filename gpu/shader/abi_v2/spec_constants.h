// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport shader ABI v2: state a shader module no longer depends on is passed as Vulkan
// specialization constants when BB_SPEC_CONST=1 (docs/SHADER_ABI_V2.ru.md step 1).
#pragma once

#include <array>
#include <span>

#include "shader/runtime_info.h"

namespace Shader::AbiV2 {

// One u32 per specialization constant. Fragment shaders use the color-export block.
inline constexpr u32 ColorSwizzleBase = 0;        // [0, 32): 8 MRTs * 4 destinations
inline constexpr u32 ColorExportFormatBase = 32;  // [32, 40): one ShaderExportFormat per MRT
inline constexpr u32 ColorConversionBase = 40;    // [40, 48): one NumberConversion per MRT
inline constexpr u32 ColorSelfScaleBase = 48;     // [48, 56): one bool per MRT
inline constexpr u32 SpecConstantCount = 56;

[[nodiscard]] constexpr u32 ColorSwizzleSpecId(u32 cb, u32 component) {
    return ColorSwizzleBase + cb * 4 + component;
}
[[nodiscard]] constexpr u32 ColorExportFormatSpecId(u32 cb) {
    return ColorExportFormatBase + cb;
}
[[nodiscard]] constexpr u32 ColorConversionSpecId(u32 cb) {
    return ColorConversionBase + cb;
}
[[nodiscard]] constexpr u32 ColorSelfScaleSpecId(u32 cb) {
    return ColorSelfScaleBase + cb;
}
static_assert(ColorSelfScaleSpecId(MaxColorBuffers - 1) < SpecConstantCount);

/// BB_SPEC_CONST=1: the generator emits specialization constants and the module key ignores the
/// fields they carry. Off: the previous compile-time path, unchanged.
[[nodiscard]] bool Enabled();

/// Fills `values` for a graphics pipeline. `color_buffers` is the pipeline key's (the values the
/// draw had), so preloaded pipelines get the same values as the first compile.
void FillColorConstants(std::span<u32> values,
                        const std::array<PsColorBuffer, MaxColorBuffers>& color_buffers);

/// Zeroes the runtime info the specialization comparison and the cached metadata keep for the
/// fields passed as specialization constants (the generator still sees their real values).
void NormalizeRuntimeInfo(RuntimeInfo& runtime_info);

/// RuntimeInfo equality with the specialization-constant fields ignored.
[[nodiscard]] bool RuntimeInfoEquals(const RuntimeInfo& a, const RuntimeInfo& b);

} // namespace Shader::AbiV2
