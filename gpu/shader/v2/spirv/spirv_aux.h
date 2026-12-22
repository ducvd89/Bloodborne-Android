// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the auxiliary SPIR-V programs a draw needs beside its own stage
// programs. Vulkan has no rect or quad list primitives, so a rect list is drawn as a triangle
// patch whose fourth vertex (the one opposite the right angle) is interpolated, and a quad list
// as a four-point patch with a passthrough evaluation shader. Hosts whose clip-distance clipping
// is broken get a fragment shader that discards where an interpolated clip distance is negative.
// These are the v2-native replacements of backend/spirv/emit_spirv_quad_rect.cpp and
// emit_spirv_discard_frag.cpp, with the same locations, decorations and export semantics: the
// old modules are compared against them by tests/test_v2_aux_and_info.cpp.
#pragma once

#include <array>
#include <vector>

#include "common/types.h"
#include "shader/runtime_info.h"

namespace GcnV2::Spirv {

enum class AuxTessKind : u8 {
    /// A quad list's four vertices as control points, reordered (1, 2, 0, 3) for the quad
    /// domain's corner order.
    QuadListTCS,
    /// A rect list's three vertices as a triangle patch; the fourth vertex is opposite the
    /// vertex at the right angle and is interpolated.
    RectListTCS,
    /// The evaluation stage of both: every tessellated vertex is control point
    /// int(v) * 2 + int(u).
    PassthroughTES,
};

/// The shader for the fragment shader's inputs (passed through or interpolated): one arrayed
/// input and output per SPI_PS_INPUT_CNTL slot the fragment stage reads, at the slot's OFFSET.
[[nodiscard]] std::vector<u32> EmitAuxTessShader(AuxTessKind kind,
                                                 const Shader::HwFragmentRuntimeInfo& fs_info);

/// For the vertex shader's misc outputs (which components carry clip distances).
[[nodiscard]] std::vector<u32> EmitDiscardFragmentShader(
    const std::array<Shader::OutputMap, 3>& outputs);

} // namespace GcnV2::Spirv
