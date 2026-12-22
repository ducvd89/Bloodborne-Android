// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport shader ABI v2: the descriptor bindings and push-data slots that have to differ per
// stage. The fragment stage keeps the numbers the first v2 slice used (Plan slot, 16384 + SGPR);
// the vertex stage starts above the old backend's whole range (PS 0.., VS from 192) so a v2
// vertex module with Plan resources cannot alias a mixed pair's old stage or the other v2 stage.
#pragma once

#include "common/types.h"
#include "shader/resource.h"

namespace Shader::AbiV2 {

/// The old backend lays a stage's buffers, images and samplers out from 0 (PS) or 192 (VS), at
/// most NUM_BUFFERS + NUM_IMAGES + NUM_SAMPLERS entries: 512 clears 192 + 120 with margin and
/// stays below the constant-table range.
inline constexpr u32 VertexResourceBindingBase = 512;

[[nodiscard]] constexpr u32 ResourceBinding(bool vertex, u32 slot) {
    return vertex ? VertexResourceBindingBase + slot : slot;
}

/// Table bindings are one per user-data SGPR (a V# in a guest table read at run time). The two
/// stages read different user-data records, so the same SGPR number must not share a binding.
inline constexpr u32 ConstantTableBindingBase = 16384;
inline constexpr u32 ConstantTableBindingStride = 32;

[[nodiscard]] constexpr u32 ConstantTableBinding(bool vertex, u32 root) {
    return ConstantTableBindingBase + (vertex ? ConstantTableBindingStride : 0u) + root;
}

/// Index into Shader::PushData::buf_offsets. The old backend hands a vertex stage its buffer
/// slots from NUM_BUFFERS - 1 down and a fragment stage from 0 up; using the same split keeps a
/// mixed or full v2 pair's sub-alignment bytes apart for up to half the array each.
[[nodiscard]] constexpr u32 BufferOffsetIndex(bool vertex, u32 slot) {
    return vertex ? NUM_BUFFERS - 1 - slot : slot;
}

static_assert(VertexResourceBindingBase >= 192 + NUM_BUFFERS + NUM_IMAGES + NUM_SAMPLERS,
              "the vertex resource range must clear the old backend's stage range");
static_assert(ConstantTableBindingStride >= NUM_USER_DATA_REGS,
              "the vertex constant-table range must clear the fragment stage's SGPRs");

} // namespace Shader::AbiV2
