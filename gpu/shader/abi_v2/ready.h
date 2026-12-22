// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: GPU-side "ready" draw ABI (BB_V2_READY). Modules built for ready draws
// resolve SRT chains directly from pushed SPI user-data registers through the session's BDA page
// table (Set 2 binding 0) and resolve T#/S# handles via fixed-size GPU hash tables (Set 2 bindings
// 1..2) into the global bindless descriptor arrays (Set 1), without per-draw Set 0 writes.
#pragma once

#include <array>
#include <cstddef>

#include "common/types.h"
#include "shader/abi_v2/bindless.h"

namespace Shader::AbiV2 {

/// Set index carrying the ready GPU page table, T#/S# lookup tables, and control block.
inline constexpr u32 ReadySet = 2;

inline constexpr u32 ReadyPageTableBinding = 0;    ///< one BDA u64 per page; the non-cache
                                                   ///< reader views it as u32 pairs, the cached
                                                   ///< reader as a u64 array with stride 8
inline constexpr u32 ReadyImageTableBinding = 1;   ///< readonly u32[] (ReadyImageEntry)
inline constexpr u32 ReadySamplerTableBinding = 2; ///< readonly u32[] (ReadySamplerEntry)
inline constexpr u32 ReadyControlBinding = 3;      ///< read-write u32[] (ReadyControlBuffer)
/// BB_V2_GPU_FLAT_PREP: the compute prep's verify counters (ReadyGpuPrepControl); graphics
/// modules do not declare it.
inline constexpr u32 ReadyGpuPrepControlBinding = 4;

/// Growable open-addressed 8-way associative GPU hash tables (2x growth, no eviction).
inline constexpr u32 ReadyImageSets = 2048;
inline constexpr u32 ReadyMaxImageSets = 16384;
inline constexpr u32 ReadyImageWays = 8;
inline constexpr u32 ReadyImageCapacity = ReadyImageSets * ReadyImageWays;

inline constexpr u32 ReadySamplerSets = 256;
inline constexpr u32 ReadyMaxSamplerSets = 4096;
inline constexpr u32 ReadySamplerWays = 8;
inline constexpr u32 ReadySamplerCapacity = ReadySamplerSets * ReadySamplerWays;

inline constexpr u32 ReadyImageEntryDwords = 12;   ///< 48 bytes
inline constexpr u32 ReadySamplerEntryDwords = 8;  ///< 32 bytes
inline constexpr u32 ReadyControlDwords = 16;      ///< 64 bytes

/// Entry flags (ReadyImageEntry::flags / ReadySamplerEntry::flags).
inline constexpr u32 ReadyEntryValid = 1u << 0;
inline constexpr u32 ReadyEntryWrittenTarget = 1u << 1;

/// Miss kinds written to ReadyControlBuffer::miss_kind.
inline constexpr u32 ReadyMissNone = 0;
inline constexpr u32 ReadyMissImage = 1;
inline constexpr u32 ReadyMissSampler = 2;

/// Tracked CE DumpConstRam 64 KiB guest-VA chunk bitmap (covers [PageTableBase, +PageTableSpan)).
inline constexpr u32 ReadyCeChunkShift = 16;
inline constexpr u32 ReadyCeChunkCount = u32{1} << (36 - ReadyCeChunkShift); ///< 1,048,576 chunks
inline constexpr u32 ReadyCeBitmapWords = ReadyCeChunkCount / 64;             ///< 16,384 u64 words

/// BB_V2_READY_TSHARP_INDEX: per-stage bindless indices in the push block, packed two u16 per
/// u32. Entry e of a stage's image half is at `image_index[e / 2]`, bits (e % 2) * 16; the
/// fragment stage owns entries 0..7 and the vertex stage entries 8..15 (same split for
/// samplers). ReadyNoIndex means "the CPU has no index: run the hash lookup".
inline constexpr u32 ReadyIndexPerStage = 8;
inline constexpr u32 ReadyIndexEntries = 2 * ReadyIndexPerStage;
inline constexpr u32 ReadyIndexWords = ReadyIndexEntries / 2;
inline constexpr u32 ReadyNoIndex = 0xFFFFu;
inline constexpr u32 ReadyFirstImageIndexMember = 12;
inline constexpr u32 ReadyFirstSamplerIndexMember = 20;
/// BB_V2_READY_FLAT_ROOTS: members 28..29 carry the low/high word of the ReadyFlatArgs row's
/// BDA (the block grows to 240 bytes; the flat row always sits after the index block).
inline constexpr u32 ReadyFirstFlatMember = 28;

/// Push-constant block used by the shared Ready VkPipelineLayout (232 bytes, 240 with
/// BB_V2_READY_FLAT_ROOTS). Both SPIR-V stages index members 0..11 directly; members 12..27
/// carry the optional u16 index pairs, 28..29 the optional flat-argument row's BDA.
struct ReadyPushData {
    std::array<u32, 16> vs_ud{};     ///< Member 0: raw SPI_SHADER_USER_DATA_VS_0..15
    std::array<u32, 16> ps_ud{};     ///< Member 1: raw SPI_SHADER_USER_DATA_PS_0..15
    float xoffset = 0.0f;            ///< Member 2
    float yoffset = 0.0f;            ///< Member 3
    float xscale = 1.0f;             ///< Member 4
    float yscale = 1.0f;             ///< Member 5
    u32 motion_param = 0;            ///< Member 6
    u32 scene_size = 0;              ///< Member 7
    u32 zero_bda_lo = 0;             ///< Member 8: BDA low of Ready 64 KiB zero page
    u32 zero_bda_hi = 0;             ///< Member 9: BDA high of Ready 64 KiB zero page
    u32 table_epoch = 1;             ///< Member 10: published lookup epoch matching bound Set 2
    u32 table_masks = 0;             ///< Member 11: low16 image_set_mask | high16 sampler_set_mask
    /// Members 12..19: packed image indices, fragment entries 0..7 then vertex 0..7.
    std::array<u32, ReadyIndexWords> image_index{};
    /// Members 20..27: packed sampler indices, same split.
    std::array<u32, ReadyIndexWords> sampler_index{};
    /// BB_V2_READY_FLAT_ROOTS: BDA of this draw's ReadyFlatArgs row (0: the module keeps the
    /// page-table reader for every root and V#).
    u32 flat_bda_lo = 0;             ///< Member 28
    u32 flat_bda_hi = 0;             ///< Member 29
};
/// The flag-off layout: the SPIR-V module only reads members 0..11 and the pipeline layout may
/// stop here on a device whose push limit is below the index block.
inline constexpr u32 ReadyBasePushBytes = 168;
inline constexpr u32 ReadyIndexPushBytes = 232;
inline constexpr u32 ReadyFlatPushBytes = 240;
static_assert(offsetof(ReadyPushData, image_index) == ReadyBasePushBytes);
static_assert(offsetof(ReadyPushData, flat_bda_lo) == ReadyIndexPushBytes);
static_assert(sizeof(ReadyPushData) == ReadyFlatPushBytes);

/// BB_V2_READY_FLAT_ROOTS: per-draw row of device addresses the recording CPU resolved with
/// BbLayer::GpuMemory. A root whose entry is 0 (not resolved by one source, nothing read) and a
/// V# slot whose tag does not match the instruction's sharp keep the page-table reader.
inline constexpr u32 ReadyFlatRootsPerStage = 16;
inline constexpr u32 ReadyFlatVSharpSlots = 8;
inline constexpr u32 ReadyFlatVSharpExtSlots = 8;
inline constexpr u32 ReadyFlatTotalVSharpSlots = ReadyFlatVSharpSlots + ReadyFlatVSharpExtSlots;
inline constexpr u32 ReadyFlatNestedSrtSlots = 8;

/// One dense V# slot of a stage: the resolved device address of the sharp's guest base plus the
/// two words the module compares the instruction's own sharp against. d1_tag carries the low 8
/// address bits in bits 0..7 and the CPU-resolved span's dword count (1..0xFFFFFF, up to 64 MiB - 4)
/// in bits 8..31 (0 = unfilled); the module clamps flat reads to that resolved byte span.
struct ReadyFlatBufferSlot {
    u32 bda_lo = 0;
    u32 bda_hi = 0;
    u32 d0 = 0;
    u32 d1_tag = 0;
};
static_assert(sizeof(ReadyFlatBufferSlot) == 16);

/// One 512-byte row of flat argument data. Field offsets are the module's constants: a stage's
/// root array is at 0 (vertex) or 128 (fragment), its V# slots at 256 or 384.
struct ReadyFlatArgs {
    std::array<u64, ReadyFlatRootsPerStage> vs_root_bda{};
    std::array<u64, ReadyFlatRootsPerStage> ps_root_bda{};
    std::array<ReadyFlatBufferSlot, ReadyFlatVSharpSlots> vs_vsharp{};
    std::array<ReadyFlatBufferSlot, ReadyFlatVSharpSlots> ps_vsharp{};
};
static_assert(offsetof(ReadyFlatArgs, ps_root_bda) == 128);
static_assert(offsetof(ReadyFlatArgs, vs_vsharp) == 256);
static_assert(offsetof(ReadyFlatArgs, ps_vsharp) == 384);
static_assert(sizeof(ReadyFlatArgs) == 512);

/// BB_V2_READY_GEOM_TESS: auxiliary stage slots placed right after the first 512 bytes of the
/// stream-ring row at `flat_bda`, keeping ReadyPushData at 240 bytes (<= 256-byte push limit).
inline constexpr u32 ReadyAuxSlotHull = 0;     ///< SwStage::TessellationControl (HS)
inline constexpr u32 ReadyAuxSlotDomain = 1;   ///< SwStage::TessellationEval (DS / hardware VS)
inline constexpr u32 ReadyAuxSlotGeometry = 2; ///< SwStage::Geometry (GS)
inline constexpr u32 ReadyAuxStageCount = 3;
inline constexpr u32 ReadyAuxStageImages = 8;
inline constexpr u32 ReadyAuxStageSamplers = 8;

struct alignas(64) ReadyAuxStageArgs {
    std::array<u32, 16> ud{};                                     ///< +0   (64 B)
    std::array<u64, ReadyFlatRootsPerStage> root_bda{};           ///< +64  (128 B)
    std::array<ReadyFlatBufferSlot, ReadyFlatVSharpSlots> vsharp{}; ///< +192 (128 B)
    std::array<u32, 4> image_index{};                             ///< +320 (16 B: 8 x u16, 0xFFFF = fallback)
    std::array<u32, 4> sampler_index{};                           ///< +336 (16 B: 8 x u16, 0xFFFF = fallback)
    std::array<u32, 8> pad{};                                     ///< +352 (32 B -> 384 B)
};
static_assert(offsetof(ReadyAuxStageArgs, ud) == 0);
static_assert(offsetof(ReadyAuxStageArgs, root_bda) == 64);
static_assert(offsetof(ReadyAuxStageArgs, vsharp) == 192);
static_assert(offsetof(ReadyAuxStageArgs, image_index) == 320);
static_assert(offsetof(ReadyAuxStageArgs, sampler_index) == 336);
static_assert(sizeof(ReadyAuxStageArgs) == 384);

/// BB_V2_READY_TYPED_HW: one pulled vertex attribute resolved on the recording CPU or the GPU
/// flat prep. The first four words are the attribute's V# (so the module forms the same range
/// check without reading the guest table per vertex), the last four are the resolved device
/// address of the V#'s base and its verified byte span. `valid` is 0 when the V# could not be
/// read; `resolved_dwords` is 0 when the range did not resolve contiguously (the element then
/// keeps the page-table reader).
struct ReadyFlatPullAttr {
    u32 d0 = 0;              ///< V# word 0
    u32 d1 = 0;              ///< V# word 1 (base high 8 bits, STRIDE in 16..29)
    u32 d2 = 0;              ///< V# word 2 (NUM_RECORDS)
    u32 d3 = 0;              ///< V# word 3 (format, DST_SEL)
    u32 bda_lo = 0;          ///< resolved base device address
    u32 bda_hi = 0;
    u32 resolved_dwords = 0; ///< contiguous span from bda_lo in dwords (0 = unresolved)
    u32 valid = 0;           ///< 1: the four V# words above were read for this draw
};
static_assert(sizeof(ReadyFlatPullAttr) == 32);
inline constexpr u32 ReadyFlatPullAttrCount = 8;

struct alignas(64) ReadyMultiStageFlatArgs {
    ReadyFlatArgs base{};                                    ///< +0   (512 B: LS/ES + PS)
    std::array<ReadyAuxStageArgs, ReadyAuxStageCount> aux{}; ///< +512 (1152 B: HS, DS, GS)
};
static_assert(offsetof(ReadyMultiStageFlatArgs, aux) == sizeof(ReadyFlatArgs));
static_assert(sizeof(ReadyMultiStageFlatArgs) == 1664);

/// BB_V2_READY_NESTED_SRT: extended flat block appended to the row when enabled. Carries
/// V# slots 8..15 and 2nd-level nested SRT BDAs (0..7) for VS and PS.
struct ReadyFlatExtArgs {
    std::array<ReadyFlatBufferSlot, ReadyFlatVSharpExtSlots> vs_vsharp_ext{}; ///< +0   (128 B)
    std::array<ReadyFlatBufferSlot, ReadyFlatVSharpExtSlots> ps_vsharp_ext{}; ///< +128 (128 B)
    std::array<u64, ReadyFlatNestedSrtSlots> vs_nested_bda{};                 ///< +256 (64 B)
    std::array<u64, ReadyFlatNestedSrtSlots> ps_nested_bda{};                 ///< +320 (64 B)
};
static_assert(offsetof(ReadyFlatExtArgs, vs_vsharp_ext) == 0);
static_assert(offsetof(ReadyFlatExtArgs, ps_vsharp_ext) == 128);
static_assert(offsetof(ReadyFlatExtArgs, vs_nested_bda) == 256);
static_assert(offsetof(ReadyFlatExtArgs, ps_nested_bda) == 320);
static_assert(sizeof(ReadyFlatExtArgs) == 384);

[[nodiscard]] constexpr u32 ReadyAuxBaseOffset(u32 aux_slot) noexcept {
    return u32(sizeof(ReadyFlatArgs)) + aux_slot * u32(sizeof(ReadyAuxStageArgs));
}
[[nodiscard]] constexpr u32 ReadyAuxUdOffset(u32 aux_slot, u32 sgpr) noexcept {
    return ReadyAuxBaseOffset(aux_slot) + u32(offsetof(ReadyAuxStageArgs, ud)) + sgpr * 4u;
}
[[nodiscard]] constexpr u32 ReadyAuxRootsOffset(u32 aux_slot) noexcept {
    return ReadyAuxBaseOffset(aux_slot) + u32(offsetof(ReadyAuxStageArgs, root_bda));
}
[[nodiscard]] constexpr u32 ReadyAuxVsharpOffset(u32 aux_slot) noexcept {
    return ReadyAuxBaseOffset(aux_slot) + u32(offsetof(ReadyAuxStageArgs, vsharp));
}
[[nodiscard]] constexpr u32 ReadyAuxImageIndexOffset(u32 aux_slot, u32 word) noexcept {
    return ReadyAuxBaseOffset(aux_slot) + u32(offsetof(ReadyAuxStageArgs, image_index)) +
           word * 4u;
}
[[nodiscard]] constexpr u32 ReadyAuxSamplerIndexOffset(u32 aux_slot, u32 word) noexcept {
    return ReadyAuxBaseOffset(aux_slot) + u32(offsetof(ReadyAuxStageArgs, sampler_index)) +
           word * 4u;
}

[[nodiscard]] constexpr u32 ReadyPackTableMasks(u32 image_set_mask,
                                                u32 sampler_set_mask) noexcept {
    return (image_set_mask & 0xFFFFu) | ((sampler_set_mask & 0xFFFFu) << 16);
}

/// 48-byte GPU image hash entry (12 x u32).
struct ReadyImageEntry {
    std::array<u32, 8> tsharp{};
    u32 spec_key = 0;
    u32 bindless_index = 0;
    u32 flags = 0;
    u32 epoch = 0;
};
static_assert(sizeof(ReadyImageEntry) == ReadyImageEntryDwords * sizeof(u32));

/// 32-byte GPU sampler hash entry (8 x u32).
struct ReadySamplerEntry {
    std::array<u32, 4> ssharp{};
    u32 spec_key = 0;
    u32 bindless_index = 0;
    u32 flags = 0;
    u32 epoch = 0;
};
static_assert(sizeof(ReadySamplerEntry) == ReadySamplerEntryDwords * sizeof(u32));

/// 64-byte GPU control & miss-feedback buffer (16 x u32 at Set 2 binding 3).
struct ReadyControlBuffer {
    u32 miss_count = 0;                          ///< word 0: atomicAdd(1u) on T#/S# miss in verify
    u32 miss_kind = 0;                           ///< word 1: ReadyMissImage / ReadyMissSampler
    u32 miss_word0 = 0;                          ///< word 2: missed sharp word 0
    u32 miss_word1 = 0;                          ///< word 3: missed sharp word 1
    u32 miss_spec_key = 0;                       ///< word 4: missed specialization key
    u32 epoch = 1;                               ///< word 5: valid epoch (= Bindless::ReleaseEpoch() + 1)
    u32 image_set_mask = ReadyImageSets - 1;     ///< word 6: active (num_image_sets - 1)
    u32 sampler_set_mask = ReadySamplerSets - 1; ///< word 7: active (num_sampler_sets - 1)
    u32 is_bound = 0;                            ///< word 8: non-zero when a Ready draw touched pass
    u32 index_mismatch = 0; ///< word 9: verify: pushed T#/S# index disagreed with the hash lookup
    u32 zero_bda_lo = 0;                         ///< word 10: zero buffer BDA low
    u32 zero_bda_hi = 0;                         ///< word 11: zero buffer BDA high
    u32 miss_epoch = 0;                          ///< word 12: push table_epoch of the missed lookup
    u32 miss_word2 = 0;                          ///< word 13: missed sharp word 2
    u32 miss_word3 = 0;                          ///< word 14: missed sharp word 3
    u32 flat_mismatch_count = 0; ///< word 15: verify: a flat read disagreed with the page-table one
};
static_assert(sizeof(ReadyControlBuffer) == ReadyControlDwords * sizeof(u32));

/// Packs compile-time image view/format specialization alongside BindlessImageKind into 15 bits.
[[nodiscard]] constexpr u32 ReadySpecKeyImage(BindlessImageKind kind, u32 dim, bool arrayed,
                                              bool cube, u32 sample_class, u32 num_conversion,
                                              bool is_srgb) noexcept {
    return (u32(kind) & 0x1Fu) | ((dim & 3u) << 5) | (u32(arrayed) << 7) | (u32(cube) << 8) |
           ((sample_class & 3u) << 9) | ((num_conversion & 7u) << 11) | (u32(is_srgb) << 14);
}

/// Packs sampler specialization bits into 9 bits (compare / sampler_edits / apply_scene_mip_bias).
[[nodiscard]] constexpr u32 ReadySpecKeySampler(bool force_unnormalized, bool force_degamma,
                                                bool gather_lz = false, bool compare = false,
                                                u32 sampler_edits = 0,
                                                bool apply_scene_mip_bias = false) noexcept {
    return u32(force_unnormalized) | (u32(force_degamma) << 1) | (u32(gather_lz) << 2) |
           (u32(compare) << 3) | ((sampler_edits & 0xFu) << 4) |
           (u32(apply_scene_mip_bias) << 8);
}

/// One 32-bit FNV/golden-ratio mix step (must stay bit-identical to spirv_ready.cpp).
[[nodiscard]] constexpr u32 ReadyHashStep(u32 h, u32 w) noexcept {
    h ^= w;
    h *= 0x9E3779B1u;
    h ^= h >> 16;
    return h;
}

[[nodiscard]] constexpr u32 ReadyHashTSharp(const std::array<u32, 8>& tsharp,
                                            u32 spec_key) noexcept {
    u32 h = 0x811C9DC5u;
    for (u32 i = 0; i < 8; ++i) {
        h = ReadyHashStep(h, tsharp[i]);
    }
    return ReadyHashStep(h, spec_key);
}

[[nodiscard]] constexpr u32 ReadyHashSSharp(const std::array<u32, 4>& ssharp,
                                            u32 spec_key) noexcept {
    u32 h = 0x811C9DC5u;
    for (u32 i = 0; i < 4; ++i) {
        h = ReadyHashStep(h, ssharp[i]);
    }
    return ReadyHashStep(h, spec_key);
}

[[nodiscard]] constexpr bool ReadyIsNullTSharp(u32 d0, u32 d1, u32 d3) noexcept {
    const bool zero_base = d0 == 0 && (d1 & 0x3Fu) == 0;
    const u32 dfmt = (d1 >> 20) & 0x3Fu;
    const u32 type = (d3 >> 28) & 0xFu;
    return zero_base || dfmt == 0 || (type & 8u) == 0;
}

[[nodiscard]] constexpr bool ReadyIsNullSSharp(u32 d0, u32 d1, u32 d2, u32 d3) noexcept {
    return (d0 | d1 | d2 | d3) == 0;
}

} // namespace Shader::AbiV2
