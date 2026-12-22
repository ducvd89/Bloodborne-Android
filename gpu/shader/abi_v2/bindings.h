// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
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

/// A multi-stage graphics pipeline (LsHs, EsGs) has up to four software stages in one Set 0, so
/// each stage needs its own resource range. The slot numbers are the layout order, not
/// Shader::SwStage's enum order: the two stages of a plain VS+PS pair keep the numbers they had
/// (Fragment 0, Vertex 512 + slot). A range holds NUM_BUFFERS + NUM_IMAGES + NUM_SAMPLERS
/// entries (120), so the 256-wide slots keep neighbouring stages apart.
inline constexpr u32 StageSlotFragment = 0;
inline constexpr u32 StageSlotTessellationControl = 1;
inline constexpr u32 StageSlotTessellationEval = 2;
inline constexpr u32 StageSlotGeometry = 3;
inline constexpr u32 StageSlotVertex = 4;
inline constexpr u32 StageSlotCompute = 5;
inline constexpr u32 NumStageSlots = 6;

[[nodiscard]] constexpr u32 ResourceBindingBase(u32 stage_slot) {
    switch (stage_slot) {
    case StageSlotTessellationControl:
        return 768;
    case StageSlotTessellationEval:
        return 1024;
    case StageSlotGeometry:
        return 1280;
    case StageSlotVertex:
        return VertexResourceBindingBase;
    default:
        return 0; // Fragment, Compute: the plan slot, as before
    }
}

[[nodiscard]] constexpr u32 ResourceBindingForSlot(u32 stage_slot, u32 slot) {
    return ResourceBindingBase(stage_slot) + slot;
}

/// Table bindings are one per user-data SGPR (a V# in a guest table read at run time). The two
/// stages read different user-data records, so the same SGPR number must not share a binding.
inline constexpr u32 ConstantTableBindingBase = 16384;
inline constexpr u32 ConstantTableBindingStride = 32;

/// BB_LAYER_MEMORY: the compute module's BDA page table, a storage buffer of u64 entries
/// (BufferCache::GetBdaPageTableBuffer). Above every per-resource slot and below the constant
/// tables: a compute module declares it only when a plan buffer is paged.
inline constexpr u32 BdaPageTableBinding = 16000;
static_assert(BdaPageTableBinding >= 512,
              "the page table must not alias the resource bindings");
static_assert(BdaPageTableBinding < ConstantTableBindingBase,
              "the page table must stay below the constant-table range");

[[nodiscard]] constexpr u32 ConstantTableBinding(bool vertex, u32 root) {
    return ConstantTableBindingBase + (vertex ? ConstantTableBindingStride : 0u) + root;
}

/// The constant-table range of a software stage: Fragment keeps +0 and Vertex +32 (the two
/// stages of a VS+PS pair keep their bindings); the tessellation and geometry stages take the
/// slots after them. Compute shares the fragment slot: a dispatch has no other stage.
[[nodiscard]] constexpr u32 ConstantTableStageSlot(u32 stage_slot) {
    switch (stage_slot) {
    case StageSlotVertex:
        return 1;
    case StageSlotTessellationControl:
        return 2;
    case StageSlotTessellationEval:
        return 3;
    case StageSlotGeometry:
        return 4;
    default:
        return 0;
    }
}

[[nodiscard]] constexpr u32 ConstantTableBindingForSlot(u32 stage_slot, u32 root) {
    return ConstantTableBindingBase +
           ConstantTableStageSlot(stage_slot) * ConstantTableBindingStride + root;
}

/// BB_V2_TABLE: one storage buffer (set 2) holds the per-draw rows; the push constant is the
/// row index and the module reads its PushData and V# buffer addresses from the row. A row is
/// the 128-byte PushData block followed by AbiV2::TableBuffers V# entries
/// `{u64 address; u32 size; u32 pad}`, so one row is a fixed stride and the shader indexes it
/// with the pushed row number. The addresses are buffer device addresses: the binder bounds
/// checks each load against the entry's size.
/// BB_V2_TABLE_DRAW_ID: the pushed word is the first row of a multi-draw series, and the vertex
/// module adds gl_DrawID; the fragment module gets the row through a flat varying at this
/// location (a builtin is only available to the vertex stage). A table pair whose game shaders
/// already use the location is refused, so the two declarations never meet.
inline constexpr u32 TableRowLocation = 29u;
/// GraphicsPipelineKey::v2_stages bit: the v2 stages read the table (BB_V2_TABLE). The stage
/// bits are the low ones; the mod push uses the top bit.
inline constexpr u32 TableStageBit = 1u << 30;
/// GraphicsPipelineKey::v2_stages bits 16..: the v2 stage with this software stage index reads a
/// flat user-data record (a SGPR outside its packed slots). A stage without the bit gets no
/// record in stage A and no user-data descriptor write in stage B. In the key because the
/// binding differs; it follows from the stage modules, so it adds no key variants of its own.
inline constexpr u32 FlatStageShift = 16;
// 8 software-stage flat-user-data bits (16..23); bits 29 and 30 are reserved for Ready and Table.
inline constexpr u32 FlatStageMask = 0xFFu << FlatStageShift;
constexpr u32 FlatStageBit(u32 sw_stage) noexcept {
    return 1u << (FlatStageShift + sw_stage);
}
inline constexpr u32 ReadyStageBit = 1u << 29;
/// BB_V2_READY_VERTEX_PULL: the Ready vertex module loads its fetch attributes itself; the
/// pipeline has no vertex input and its draws bind no vertex buffers.
inline constexpr u32 VertexPullStageBit = 1u << 28;
inline constexpr u32 TableSet = 2;
inline constexpr u32 TableBinding = 0;
/// Entries in one row: the vertex stage's buffers first, then the fragment stage's, so one
/// draw's two stages never share an entry.
inline constexpr u32 TableStageBuffers = 16;
inline constexpr u32 TableBuffers = TableStageBuffers * 2;
/// The flat user-data record of each stage: one entry after the V# entries. A table module
/// reads the SGPRs outside its packed mask through this entry, so set 0 holds no per-draw
/// user-data descriptor and its updates stop changing between draws.
inline constexpr u32 TableFlatEntries = 2;
inline constexpr u32 TableEntries = TableBuffers + TableFlatEntries;
inline constexpr u32 TablePushDwords = (sizeof(Shader::PushData) + 3u) / 4u;
inline constexpr u32 TableEntryDwords = 4u;
inline constexpr u32 TableRowDwords = TablePushDwords + TableEntries * TableEntryDwords;
inline constexpr u32 TableRowBytes = TableRowDwords * sizeof(u32);
static_assert(sizeof(Shader::PushData) == 128, "the table row starts with the push block");
static_assert(TableRowBytes % 16u == 0, "rows keep the stream ring's alignment");

/// The dword of the row a V# entry's address starts at.
[[nodiscard]] constexpr u32 TableEntryDword(u32 index) noexcept {
    return TablePushDwords + index * TableEntryDwords;
}

/// The first entry index of a stage's half of the row.
[[nodiscard]] constexpr u32 TableStageBase(bool vertex) noexcept {
    return vertex ? 0u : TableStageBuffers;
}

/// The row entry holding a stage's flattened user data.
[[nodiscard]] constexpr u32 TableFlatEntry(bool vertex) noexcept {
    return TableBuffers + (vertex ? 0u : 1u);
}

/// Each software stage of a multi-stage pipeline gets an eight-entry slice, so the tessellation
/// and geometry modules cannot overwrite the vertex or fragment stage's bytes.
inline constexpr u32 MultistageBufferOffsetSlice = 8;

/// Index into Shader::PushData::buf_offsets. `buffer_ordinal` is the dense position of a plan
/// Buffer among the plan's Buffer resources (TableBufferIndex order), not the plan slot: a slot
/// is a global resource index that images, samplers and constants advance too, so it can pass
/// NUM_BUFFERS while the plan binds far fewer buffers than the array holds (NVIDIA's 16-byte
/// storage alignment used to refuse exactly those programs, plan_buffer_offset).
/// The old backend hands a vertex stage its buffer slots from NUM_BUFFERS - 1 down and a
/// fragment stage from 0 up; using the same split keeps a mixed or full v2 pair's sub-alignment
/// bytes apart for up to half the array each.
[[nodiscard]] constexpr u32 BufferOffsetIndex(u32 stage_slot, u32 buffer_ordinal) {
    switch (stage_slot) {
    case StageSlotVertex:
        return NUM_BUFFERS - 1 - buffer_ordinal;
    case StageSlotTessellationControl:
        return 1 * MultistageBufferOffsetSlice + buffer_ordinal;
    case StageSlotTessellationEval:
        return 2 * MultistageBufferOffsetSlice + buffer_ordinal;
    case StageSlotGeometry:
        return 3 * MultistageBufferOffsetSlice + buffer_ordinal;
    default:
        return buffer_ordinal; // Fragment, Compute: 0 + ordinal, as the old PS
    }
}

/// Whether every buffer of a multi-stage module fits its stage's BufferOffsetIndex slice. The
/// fragment stage is capped too: its 0 + ordinal slice ends where the tessellation control
/// stage's begins. A plain VS+PS pair keeps the old split and is not checked here.
[[nodiscard]] constexpr bool MultistageBufferOffsetsFit(u32 stage_slot, u32 num_buffers) {
    return stage_slot == StageSlotVertex || stage_slot == StageSlotCompute ||
           num_buffers <= MultistageBufferOffsetSlice;
}

static_assert(VertexResourceBindingBase >= 192 + NUM_BUFFERS + NUM_IMAGES + NUM_SAMPLERS,
              "the vertex resource range must clear the old backend's stage range");
static_assert(ConstantTableBindingStride >= NUM_USER_DATA_REGS,
              "the vertex constant-table range must clear the fragment stage's SGPRs");

} // namespace Shader::AbiV2
