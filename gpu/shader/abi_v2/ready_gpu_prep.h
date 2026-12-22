// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: BB_V2_GPU_FLAT_PREP, the compute-side half of the Ready ABI. A compact
// 52-byte push block names the pass constants once and the draw's row with a 4-byte id; a compute
// shader builds that row (flat roots, V# slots, T#/S# bindless indices, user data) from an
// immutable per-pipeline plan, the draw's input record and the same Set 2 tables the graphics
// modules read. The row is device-local memory; the graphics module then reads everything but the
// pass constants from PhysicalStorageBuffer at row_bda.
#pragma once

#include <array>
#include <cstddef>

#include "common/types.h"
#include "shader/abi_v2/ready.h"

namespace Shader::AbiV2 {

/// The compact push block: 48 bytes pushed once per pass (or when a pass field changes) and the
/// draw's row id at offset 48 (4 bytes, the only per-draw push constant).
struct ReadyCompactPassPush {
    float xoffset = 0.0f;
    float yoffset = 0.0f;
    float xscale = 1.0f;
    float yscale = 1.0f;
    u32 motion_param = 0;
    u32 scene_size = 0;
    u32 zero_bda_lo = 0;
    u32 zero_bda_hi = 0;
    u32 table_epoch = 1;
    u32 table_masks = 0;
    u32 rows_base_bda_lo = 0;
    u32 rows_base_bda_hi = 0;
};
static_assert(sizeof(ReadyCompactPassPush) == 48);
inline constexpr u32 ReadyCompactDrawIdOffset = 48;
inline constexpr u32 ReadyCompactPushBytes = 52;
/// A draw id of this value means "no row": the module keeps the page-table reader and a zero
/// user-data record (the CPU fallback path fills a real row instead, so this is only a guard).
inline constexpr u32 ReadyCompactNoRow = 0xFFFFFFFFu;

/// One device-local row of a single-stage Ready draw, 64-byte aligned. The first 512 bytes are
/// ReadyFlatArgs, so the existing flat-root/typed readers address it unchanged; the user data and
/// the packed T#/S# indices follow it.
struct alignas(64) ReadyGpuDrawRow {
    ReadyFlatArgs flat{};
    std::array<u32, 16> vs_ud{};
    std::array<u32, 16> ps_ud{};
    std::array<u32, ReadyIndexWords> image_index{};
    std::array<u32, ReadyIndexWords> sampler_index{};
    /// BB_V2_READY_TYPED_HW: the pulled vertex attributes' V#s and resolved base addresses.
    std::array<ReadyFlatPullAttr, ReadyFlatPullAttrCount> pull{};
    /// BB_GAME_VK_DIRECT_MOTION_DYNAMIC: per-draw object motion parameter (0: static/off).
    u32 motion_param = 0;
};
static_assert(offsetof(ReadyGpuDrawRow, vs_ud) == sizeof(ReadyFlatArgs));
static_assert(offsetof(ReadyGpuDrawRow, ps_ud) == sizeof(ReadyFlatArgs) + 64);
static_assert(offsetof(ReadyGpuDrawRow, image_index) == sizeof(ReadyFlatArgs) + 128);
static_assert(offsetof(ReadyGpuDrawRow, sampler_index) == sizeof(ReadyFlatArgs) + 160);
static_assert(offsetof(ReadyGpuDrawRow, pull) == 704);
static_assert(offsetof(ReadyGpuDrawRow, motion_param) == 960);
static_assert(sizeof(ReadyGpuDrawRow) == 1024);
static_assert((sizeof(ReadyGpuDrawRow) % 64) == 0);
inline constexpr u32 ReadyFlatPullAttrRowOffsetSingle = offsetof(ReadyGpuDrawRow, pull);

/// The same row for BB_V2_READY_GEOM_TESS: ReadyMultiStageFlatArgs (base 512 B + HS/DS/GS aux
/// blocks at +512) stays the module's address space, and the main stages' user data and indices
/// follow the 1664-byte flat block.
struct alignas(64) ReadyGpuMultiDrawRow {
    ReadyMultiStageFlatArgs flat{};
    std::array<u32, 16> vs_ud{};
    std::array<u32, 16> ps_ud{};
    std::array<u32, ReadyIndexWords> image_index{};
    std::array<u32, ReadyIndexWords> sampler_index{};
    /// BB_V2_READY_TYPED_HW: unused by a multistage (never pulled) pair; kept so one row stride
    /// covers both forms and the prep shader can write the array unconditionally.
    std::array<ReadyFlatPullAttr, ReadyFlatPullAttrCount> pull{};
    /// BB_GAME_VK_DIRECT_MOTION_DYNAMIC: per-draw object motion parameter (0: static/off).
    u32 motion_param = 0;
};
static_assert(offsetof(ReadyGpuMultiDrawRow, vs_ud) == sizeof(ReadyMultiStageFlatArgs));
static_assert(offsetof(ReadyGpuMultiDrawRow, image_index) == sizeof(ReadyMultiStageFlatArgs) + 128);
static_assert(offsetof(ReadyGpuMultiDrawRow, pull) == 1856);
static_assert(offsetof(ReadyGpuMultiDrawRow, motion_param) == 2112);
static_assert(sizeof(ReadyGpuMultiDrawRow) == 2176);
static_assert((sizeof(ReadyGpuMultiDrawRow) % 64) == 0);
inline constexpr u32 ReadyFlatPullAttrRowOffsetMulti = offsetof(ReadyGpuMultiDrawRow, pull);

[[nodiscard]] constexpr u32 ReadyFlatPullAttrRowOffset(bool multistage) noexcept {
    return multistage ? ReadyFlatPullAttrRowOffsetMulti : ReadyFlatPullAttrRowOffsetSingle;
}

[[nodiscard]] constexpr u32 ReadyGpuRowExtOffset(bool multistage) noexcept {
    return multistage ? u32(sizeof(ReadyGpuMultiDrawRow)) : u32(sizeof(ReadyGpuDrawRow));
}
[[nodiscard]] constexpr u32 ReadyGpuRowBytes(bool multistage, bool nested_srt = false) noexcept {
    return ReadyGpuRowExtOffset(multistage) + (nested_srt ? u32(sizeof(ReadyFlatExtArgs)) : 0u);
}
[[nodiscard]] constexpr u32 ReadyGpuRowVsUdOffset(bool multistage) noexcept {
    return multistage ? u32(offsetof(ReadyGpuMultiDrawRow, vs_ud))
                      : u32(offsetof(ReadyGpuDrawRow, vs_ud));
}
[[nodiscard]] constexpr u32 ReadyGpuRowPsUdOffset(bool multistage) noexcept {
    return multistage ? u32(offsetof(ReadyGpuMultiDrawRow, ps_ud))
                      : u32(offsetof(ReadyGpuDrawRow, ps_ud));
}
[[nodiscard]] constexpr u32 ReadyGpuRowImageIndexOffset(bool multistage) noexcept {
    return multistage ? u32(offsetof(ReadyGpuMultiDrawRow, image_index))
                      : u32(offsetof(ReadyGpuDrawRow, image_index));
}
[[nodiscard]] constexpr u32 ReadyGpuRowSamplerIndexOffset(bool multistage) noexcept {
    return multistage ? u32(offsetof(ReadyGpuMultiDrawRow, sampler_index))
                      : u32(offsetof(ReadyGpuDrawRow, sampler_index));
}
[[nodiscard]] constexpr u32 ReadyGpuRowMotionParamOffset(bool multistage) noexcept {
    return multistage ? u32(offsetof(ReadyGpuMultiDrawRow, motion_param))
                      : u32(offsetof(ReadyGpuDrawRow, motion_param));
}

/// The plan's descriptor resolve recipe: exactly the fields render/v2_bind_tables.cpp reads, so
/// the compute shader resolves a V#/T#/S# from the draw's user data and the guest table the same
/// way the recording CPU does.
inline constexpr u32 ReadyGpuPrepResolveWords = 8;
struct ReadyGpuPrepResolve {
    u32 dwords = 0;
    u32 table_mask = 0;
    std::array<u32, ReadyGpuPrepResolveWords> source{};
    std::array<u32, ReadyGpuPrepResolveWords> immediate{};
    std::array<u32, ReadyGpuPrepResolveWords> table_offset{};
};
static_assert(sizeof(ReadyGpuPrepResolve) ==
              2 * sizeof(u32) + 3 * ReadyGpuPrepResolveWords * sizeof(u32));

struct ReadyGpuPrepVSharp {
    u32 slot = 0;
    ReadyGpuPrepResolve resolve{};
};
static_assert(sizeof(ReadyGpuPrepVSharp) == sizeof(u32) + sizeof(ReadyGpuPrepResolve));

/// One T#/S# the stage reads through the Set 2 hash: the plan bakes the module's spec key, the
/// compute shader hashes the live sharp with it and walks the 8-way bucket.
inline constexpr u32 ReadyGpuPrepIndexApplySceneMipBias = 1u << 0;
inline constexpr u32 ReadyGpuPrepIndexForceDegamma = 1u << 1;
inline constexpr u32 ReadyGpuPrepIndexSampler = 1u << 2;
struct ReadyGpuPrepIndexSlot {
    u32 ordinal = 0;
    u32 spec_key = 0;
    u32 flags = 0;
    u32 pad = 0;
    ReadyGpuPrepResolve resolve{};
};
static_assert(sizeof(ReadyGpuPrepIndexSlot) == 4 * sizeof(u32) + sizeof(ReadyGpuPrepResolve));

inline constexpr u32 ReadyGpuPrepPlanVersion = 2;
inline constexpr u32 ReadyGpuPrepPlanMultistage = 1u << 0;
/// BB_V2_READY_TYPED_HW: the prep resolves the VS's pulled attributes (ReadyGpuPrepPull) and
/// keeps V# element spans to a bounded prefix instead of refusing a large or non-contiguous V#.
inline constexpr u32 ReadyGpuPrepPlanTypedHw = 1u << 1;
/// BB_V2_READY_NESTED_SRT: the prep resolves 2nd-level nested SRTs and V# slots 8..15.
inline constexpr u32 ReadyGpuPrepPlanNestedSrt = 1u << 2;
/// The contiguous prefix the prep (and the CPU row) resolves for one V# / pulled attribute.
/// Reads past it keep the page-table reader; a small window keeps the prep's page walk bounded.
inline constexpr u32 ReadyGpuPrepTypedHwPrefixBytes = 1u << 20;
inline constexpr u32 ReadyGpuPrepMaxStages = 5; ///< VS, FS, HS, DS, GS
inline constexpr u32 ReadyGpuPrepMaxVSharp = 8;
inline constexpr u32 ReadyGpuPrepMaxIndices = 8;
inline constexpr u32 ReadyGpuPrepMaxPulled = ReadyFlatPullAttrCount;

/// BB_V2_READY_TYPED_HW: one pulled attribute's V# source. The compute shader reads the V#
/// words through the page table at vs_ud[sgpr_base] + dword_offset * 4 for the draw's vertex
/// stage and writes the ReadyFlatPullAttr entry.
struct ReadyGpuPrepPullAttr {
    u32 sgpr_base = 0;
    u32 dword_offset = 0;
};
static_assert(sizeof(ReadyGpuPrepPullAttr) == 8);

/// One stage's immutable slice of the plan. `aux_slot` is ReadyAuxSlot* for HS/DS/GS (their
/// arguments live in ReadyMultiStageFlatArgs) and 0xFFFFFFFF for the VS/FS main stages.
struct ReadyGpuPrepStage {
    u32 root_mask = 0;
    u32 aux_slot = 0xFFFFFFFFu;
    std::array<u32, ReadyFlatRootsPerStage> root_bytes{};
    u32 vsharp_count = 0;
    std::array<ReadyGpuPrepVSharp, ReadyGpuPrepMaxVSharp> vsharp{};
    u32 image_count = 0;
    std::array<ReadyGpuPrepIndexSlot, ReadyGpuPrepMaxIndices> images{};
    u32 sampler_count = 0;
    std::array<ReadyGpuPrepIndexSlot, ReadyGpuPrepMaxIndices> samplers{};
};
static_assert(offsetof(ReadyGpuPrepStage, root_bytes) == 8);
static_assert(offsetof(ReadyGpuPrepStage, vsharp_count) == 72);
static_assert(offsetof(ReadyGpuPrepStage, vsharp) == 76);
static_assert(offsetof(ReadyGpuPrepStage, images) == 76 + ReadyGpuPrepMaxVSharp * sizeof(ReadyGpuPrepVSharp) + 4);
static_assert(sizeof(ReadyGpuPrepStage) < 4096);

/// BB_V2_READY_TYPED_HW: the vertex stage's pulled attributes, already resolved to the V#'s
/// table location by the CPU (the plan is immutable per pipeline).
struct ReadyGpuPrepPull {
    u32 count = 0;
    u32 stage = 0xFFFFFFFFu; ///< u32(Shader::SwStage::Vertex) when the pair is pulled
    std::array<ReadyGpuPrepPullAttr, ReadyGpuPrepMaxPulled> attr{};
};
static_assert(sizeof(ReadyGpuPrepPull) == 2 * sizeof(u32) + ReadyGpuPrepMaxPulled * 2 * sizeof(u32));

/// BB_V2_READY_NESTED_SRT: per-stage 2nd-level SRT pointer metadata and extra V# slots (8..15).
struct ReadyGpuPrepNestedSrtEntry {
    u32 root = 0;
    u32 ptr_offset = 0;
    u32 bytes = 0;
};
static_assert(sizeof(ReadyGpuPrepNestedSrtEntry) == 12);

struct ReadyGpuPrepNestedDesc {
    u32 nested_mask = 0;
    std::array<u32, ReadyGpuPrepResolveWords> ptr_offset{};
};
static_assert(sizeof(ReadyGpuPrepNestedDesc) == 36);

struct ReadyGpuPrepStageExt {
    u32 vsharp_ext_count = 0;
    u32 nested_srt_count = 0;
    std::array<ReadyGpuPrepVSharp, ReadyFlatVSharpExtSlots> vsharp_ext{};
    std::array<ReadyGpuPrepNestedSrtEntry, ReadyFlatNestedSrtSlots> nested_srt{};
    std::array<ReadyGpuPrepNestedDesc, ReadyFlatTotalVSharpSlots> vsharp_nested{};
    std::array<ReadyGpuPrepNestedDesc, ReadyGpuPrepMaxIndices> image_nested{};
    std::array<ReadyGpuPrepNestedDesc, ReadyGpuPrepMaxIndices> sampler_nested{};
};
static_assert(sizeof(ReadyGpuPrepStageExt) == 2120);

/// The whole plan. Plans live in one persistent host-visible buffer at a fixed 24 KiB stride so
/// a plan id is an array index the compute shader can scale without a table.
struct alignas(64) ReadyGpuPrepPlan {
    u32 version = ReadyGpuPrepPlanVersion;
    u32 flags = 0;
    u32 row_stride = sizeof(ReadyGpuDrawRow);
    u32 stage_mask = 0; ///< bits u32(Shader::SwStage) of the stages the plan fills
    std::array<ReadyGpuPrepStage, ReadyGpuPrepMaxStages> stages{};
    ReadyGpuPrepPull pull{};
    /// BB_V2_READY_NESTED_SRT: [0] = Vertex, [1] = Fragment.
    std::array<ReadyGpuPrepStageExt, 2> ext{};
};
static_assert(sizeof(ReadyGpuPrepPlan) <= 24576);
static_assert(offsetof(ReadyGpuPrepPlan, ext) == 14428);
inline constexpr u32 ReadyGpuPrepPlanStride = 24576;

/// Offsets the compute shader mirrors with layout(offset): the plan's stage array and the row's
/// image/sampler halves. Everything else is reached through the named structs.
inline constexpr u32 ReadyGpuPrepStagesOffset = offsetof(ReadyGpuPrepPlan, stages);
inline constexpr u32 ReadyGpuPrepStageStride = sizeof(ReadyGpuPrepStage);
inline constexpr u32 ReadyGpuPrepResolveStride = sizeof(ReadyGpuPrepResolve);
inline constexpr u32 ReadyGpuPrepVSharpStride = sizeof(ReadyGpuPrepVSharp);
inline constexpr u32 ReadyGpuPrepIndexSlotStride = sizeof(ReadyGpuPrepIndexSlot);
static_assert(ReadyGpuPrepResolveStride == 104);
static_assert(ReadyGpuPrepVSharpStride == 108);
static_assert(ReadyGpuPrepIndexSlotStride == 120);
static_assert(ReadyGpuPrepStageStride == 2868);
static_assert(ReadyGpuPrepStagesOffset == 16);
static_assert(offsetof(ReadyGpuPrepStage, vsharp) == 76);
static_assert(offsetof(ReadyGpuPrepStage, images) == 944);
static_assert(offsetof(ReadyGpuPrepStage, samplers) == 1908);
/// The pull block follows the five stage slices the compute shader mirrors word by word.
inline constexpr u32 ReadyGpuPrepPullOffset =
    ReadyGpuPrepStagesOffset + ReadyGpuPrepMaxStages * ReadyGpuPrepStageStride;
inline constexpr u32 ReadyGpuPrepPullStride = sizeof(ReadyGpuPrepPullAttr);
static_assert(ReadyGpuPrepPullOffset == 14356);
static_assert(ReadyGpuPrepPullOffset % sizeof(u32) == 0);

/// One draw's compute input, written to a host-visible ring. The row id is the index into the
/// pass's row buffer; the plan id is the pipeline's immutable plan.
inline constexpr u32 ReadyGpuPrepInputVerify = 1u << 0;
struct alignas(64) ReadyGpuPrepInput {
    u32 plan_id = 0;
    u32 flags = 0;
    u32 table_epoch = 1;
    u32 table_masks = 0;
    u32 page_shift = 0;
    u32 row_id = 0;
    u32 aux_stage_mask = 0;
    u32 motion_param = 0;
    std::array<u32, 16> vs_ud{};
    std::array<u32, 16> ps_ud{};
    std::array<std::array<u32, 16>, ReadyAuxStageCount> aux_ud{};
    /// BB_V2_GPU_FLAT_PREP=verify: the BDA of the CPU reference row (0 when not verifying).
    u32 verify_row_bda_lo = 0;
    u32 verify_row_bda_hi = 0;
    /// BB_V2_READY_CE_RING: BDA of ReadyGpuPrepCeOverrides (0 when no CE root is redirected).
    u32 ce_override_bda_lo = 0;
    u32 ce_override_bda_hi = 0;
};
static_assert(offsetof(ReadyGpuPrepInput, motion_param) == 28);
static_assert(offsetof(ReadyGpuPrepInput, ce_override_bda_lo) == 90 * sizeof(u32));
static_assert(offsetof(ReadyGpuPrepInput, ce_override_bda_hi) == 91 * sizeof(u32));
static_assert(sizeof(ReadyGpuPrepInput) == 384);
static_assert((sizeof(ReadyGpuPrepInput) % 64) == 0);

/// BB_V2_READY_CE_RING: per-draw list of constant-only roots redirected to CE snapshot BDAs.
/// Each byte k in keys[0..1] packs (stage << 4) | root.
struct alignas(64) ReadyGpuPrepCeOverrides {
    u32 count = 0;
    u32 pad = 0;
    u32 keys[2]{};
    u64 bda[6]{};
};
static_assert(sizeof(ReadyGpuPrepCeOverrides) == 64);
static_assert(offsetof(ReadyGpuPrepCeOverrides, keys) == 8);
static_assert(offsetof(ReadyGpuPrepCeOverrides, bda) == 16);

/// The compute pipeline's push block: the three base addresses of the rings/plans/rows and the
/// number of invocations the caller dispatched. A non-zero `slot_list_bda` names a packed list of
/// slot indices: invocation `gid` reads `slot_list_bda[gid]` instead of `first_input + gid`, so a
/// wave with gaps between its runs still costs one dispatch.
struct ReadyGpuPrepDispatchPush {
    u32 input_bda_lo = 0;
    u32 input_bda_hi = 0;
    u32 plan_bda_lo = 0;
    u32 plan_bda_hi = 0;
    u32 rows_bda_lo = 0;
    u32 rows_bda_hi = 0;
    u32 num_draws = 0;
    u32 first_input = 0;
    u32 slot_list_bda_lo = 0;
    u32 slot_list_bda_hi = 0;
};
static_assert(sizeof(ReadyGpuPrepDispatchPush) == 40);

/// The verify control buffer (host-cached): the compute shader counts rows that disagree with
/// the CPU reference row, and the last mismatch's draw id.
inline constexpr u32 ReadyGpuPrepControlDwords = 8;
struct ReadyGpuPrepControl {
    u32 mismatch_count = 0; ///< word 0: atomicAdd on a word/value disagreement
    u32 checked_count = 0;  ///< word 1: rows compared
    u32 last_row_id = 0;    ///< word 2
    u32 last_word = 0;      ///< word 3: first disagreeing dword
    u32 expected = 0;       ///< word 4
    u32 actual = 0;         ///< word 5
    u32 reserved[2]{}; ///< word 6: verify-flagged invocations, word 7: those with a reference
};
static_assert(sizeof(ReadyGpuPrepControl) == ReadyGpuPrepControlDwords * sizeof(u32));

} // namespace Shader::AbiV2
