// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: the resource plan. It is built once per program, before the
// draw, from the typed memory nodes: every V#/T#/S# use is traced to a stable reference (user
// data root, byte offset, dwords) and deduplicated into a permanent slot list. Uses whose
// descriptor cannot be traced statically become the explicit "dynamic" class.
#pragma once

#include <array>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "shader/v2/ir/program.h"
#include "shader/v2/plan/sampler_edits.h"
#include "shader/v2/plan/trace.h"

namespace GcnV2::Plan {

enum class ResourceKind : u8 {
    Buffer,
    Image,
    Sampler,
    Constant,
    Shared,
    /// The 64 KiB GDS window (BufferCache::GetGdsBuffer), one slot per program. Its usage
    /// carries UsageAtomic for DS_APPEND/DS_CONSUME; the binder attaches the GDS storage
    /// buffer at the plan slot like any other Buffer resource. Append/consume address the
    /// counter as `(M0[31:16] + DS offset) / 4` dwords, so the whole window must be bound at
    /// byte offset 0. A program with only append/consume still needs the slot.
    Gds,
};

enum ResourceUsage : u32 {
    UsageRead = 1u << 0,
    UsageWrite = 1u << 1,
    UsageAtomic = 1u << 2,
    UsageSample = 1u << 3,
    UsageGather = 1u << 4,
    UsageLoad = 1u << 5,
    UsageStore = 1u << 6,
    UsageQuery = 1u << 7,
    UsageCompare = 1u << 8,
    UsageFormatted = 1u << 9,
    UsageTyped = 1u << 10,
    UsageR128 = 1u << 11,
    UsageArray = 1u << 12,
    /// IMAGE_GATHER4*_LZ is lowered with four explicit-LOD samples at level zero. The lowering
    /// emits normalized coordinates at texel centres and needs one exact texel per sample, so
    /// the binder must attach `GatherLevelZeroSampler(EditedSampler(sharp))` on the slot that
    /// carries this flag: point xy filters, max aniso 1, minLod 0, no LOD bias and
    /// force_unnormalized cleared. The flag splits the sampler resource from other uses of the
    /// same S#, so a plain sample of that S# keeps its own slot and filters.
    ///
    /// force_unnormalized on the *original* S# is a hard precondition the plan cannot see: the
    /// shader scales the incoming coordinates by the extent unless the instruction has UNRM, so
    /// a non-UNRM use of a force-unnormalized S# is already mis-scaled (the old frontend folds
    /// the runtime bit into the coordinate path, resource_patching_pass.cpp). The plan does not
    /// record UNRM per use, so the binder rule is deliberately conservative: an S# with
    /// force_unnormalized set is refused/falls back for the draw; clearing it on the clone only
    /// makes the emitted normalized coordinates read correctly.
    UsageGatherLevelZero = 1u << 13,
};

const char* ResourceKindName(ResourceKind kind) noexcept;

/// Absent slot in `Plan::node_slots` (a dynamic use, or a node without a resource).
inline constexpr u32 NoSlot = 0xFFFFFFFFu;

/// Where one descriptor dword comes from. A V# assembled from separate S_LOADs has one source
/// per dword; a contiguous descriptor read from one S_LOAD has one source per dword too.
struct DwordSource {
    RefKind kind = RefKind::None;
    u32 root = 0;
    u32 offset = 0;
    u64 value = 0; ///< immediate bits, so two constant descriptors do not merge
    u32 modified = 0; ///< and/or post operations applied to this dword
    u32 benign_ops = 0; ///< of `modified`, the recognized S# dword 0 edits (SamplerEdit bits)
    u64 patch = 0;    ///< hash of those operations (different masks are different resources)
    bool table = false; ///< root is a constant-table pointer (binding 16384 + root)
    bool nested_table = false; ///< 2nd-level SRT: *(*(ud[root] + ptr_offset) + offset)
    u32 ptr_offset = 0;        ///< byte offset in SRT1 of the 64-bit SRT2 pointer

    [[nodiscard]] bool operator==(const DwordSource& other) const noexcept {
        return kind == other.kind && root == other.root && offset == other.offset &&
               value == other.value && modified == other.modified &&
               benign_ops == other.benign_ops && patch == other.patch &&
               table == other.table && nested_table == other.nested_table &&
               ptr_offset == other.ptr_offset;
    }
};

struct Resource;
struct Plan;

/// The data/number format of a formatted buffer access (BUFFER_*_FORMAT_*), as the V# the draw
/// binds carries it. The format is draw state, so the module depends on it: the pipeline key
/// must include it exactly as the old path's BufferSpecialization does. Typed MTBUF formats come
/// from the instruction and are not stored here.
struct BufferFormat {
    Gcn::DataFormat data_format = Gcn::DataFormat::FormatInvalid;
    Gcn::NumberFormat num_format = Gcn::NumberFormat::Uint;
    Gcn::CompMapping swizzle = Gcn::IdentityMapping;
    Gcn::NumberConversion num_conversion = Gcn::NumberConversion::None;
    u16 raw_dfmt = 0; ///< the descriptor/instruction bits, for refusal messages
    u16 raw_nfmt = 0;
    /// The format is defined: the draw's V# named one, including the zero format (data_format
    /// FormatInvalid, where typed reads are zero and typed stores are dropped). A typed
    /// instruction with dfmt 0 names no format and is refused before this (FormatOfInstruction).
    bool valid = false;

    [[nodiscard]] bool operator==(const BufferFormat& other) const noexcept {
        return valid == other.valid && data_format == other.data_format &&
               num_format == other.num_format && num_conversion == other.num_conversion &&
               swizzle == other.swizzle;
    }
};

/// The formats the v2 buffer path lowers; mirrors the old frontend's LowerBufferFormatToRaw.
[[nodiscard]] bool FormatSupported(const BufferFormat& format) noexcept;

/// A V# as the draw binds it, remapped the way the old path's AccessFormat does.
[[nodiscard]] BufferFormat FormatOfSharp(const Gcn::Buffer& sharp) noexcept;

/// An MTBUF instruction's own format (raw descriptor bits).
[[nodiscard]] BufferFormat FormatOfInstruction(u16 dfmt, u16 nfmt) noexcept;

/// Reads the V# of every formatted buffer resource (`UsageFormatted`) and stores its format in
/// `Resource::format`. The binder calls this with the flattened user data of the draw; a
/// resource whose sharp cannot be read (or whose format the v2 path does not lower) fails with
/// a detail for the buffer_form refusal.
using BufferFormatFetcher = std::function<bool(const Resource& resource, Gcn::Buffer& sharp)>;
[[nodiscard]] bool ResolveBufferFormats(Plan& plan, const BufferFormatFetcher& fetch,
                                        std::string* error = nullptr);

struct Resource {
    ResourceKind kind = ResourceKind::Buffer;
    RefKind ref = RefKind::None;
    u32 root = 0;   ///< user-data SGPR root of dword 0 (0 for shared/GDS)
    u32 offset = 0; ///< byte offset of dword 0 from the root
    std::array<DwordSource, 8> sources{};
    u8 source_count = 0;
    u32 dwords = 0;
    u32 usage = 0; ///< ResourceUsage bits union over all uses
    u32 uses = 0;
    u32 modified = 0; ///< descriptor dwords rewritten by and/or immediate
    u32 sampler_edits = 0; ///< SamplerEdit bits the shader applies to this S# (dword 0)
    u32 image_mods = 0;
    u16 dfmt = 0;
    u16 nfmt = 0;
    BufferFormat format; ///< set for UsageFormatted buffers by ResolveBufferFormats
    u32 slot = 0; ///< stable index in the plan (not a Vulkan binding)

    /// The S# a draw reads, with the shader's recognized edits applied. The translator binds
    /// samplers by slot and does not read the descriptor, so the future descriptor binder is
    /// the caller; the function is pure and lives in sampler_edits.h. AnisoOffAtLod0 stays
    /// conditional on the T# LOD, and this slot may be shared by plain and edited uses.
    [[nodiscard]] Gcn::Sampler EditedSampler(Gcn::Sampler sharp) const noexcept {
        return ApplySamplerEdits(sharp, sampler_edits);
    }
};

struct DynamicUse {
    ResourceKind kind = ResourceKind::Buffer;
    DynamicReason reason = DynamicReason::None;
    u32 uses = 0;
};

struct Plan {
    std::vector<Resource> resources;
    std::vector<DynamicUse> dynamic;
    /// One entry per Program::mem entry: the slot of its buffer/image resource and, for a
    /// sampled image, of its sampler. NoSlot when the use is dynamic or has no resource.
    std::vector<u32> node_slots;
    std::vector<u32> node_sampler_slots;
    /// Why a node's sampler has no plan slot (None when it has one). The corpus report uses the
    /// reason to separate a bindless S# from a constant table the planner could not follow.
    std::vector<DynamicReason> node_sampler_reasons;
    u64 memory_instructions = 0;
    u64 resource_uses = 0; ///< traced + immediate + dynamic
    u64 traced = 0;
    u64 immediate = 0;
    u64 dynamic_uses = 0;
    u64 constant_uses = 0;
    u64 shared_uses = 0;
    u64 gds_uses = 0;
    u64 export_nodes = 0;
    u64 interp_nodes = 0;
    u64 clock_nodes = 0;
    u64 swizzle_nodes = 0;
    u64 cache_nodes = 0;

    [[nodiscard]] u64 Count(ResourceKind kind) const;
    [[nodiscard]] u64 Resources() const {
        return resources.size();
    }
};

/// Builds the plan from one translated program. No draw state is read.
Plan BuildPlan(const Ir::Program& program);

/// Corpus aggregation over many programs.
struct Stats {
    u64 programs = 0;
    u64 memory_instructions = 0;
    u64 resource_uses = 0;
    u64 traced = 0;
    u64 immediate = 0;
    u64 dynamic_uses = 0;
    u64 constant_uses = 0;
    u64 shared_uses = 0;
    u64 gds_uses = 0;
    u64 export_nodes = 0;
    u64 interp_nodes = 0;
    u64 clock_nodes = 0;
    u64 swizzle_nodes = 0;
    u64 resources = 0;
    std::map<ResourceKind, u64> resources_by_kind;
    std::map<ResourceKind, u64> dynamic_by_kind;
    std::map<DynamicReason, u64> dynamic_by_reason;
};

void Add(Stats& stats, const Plan& plan);
void Merge(Stats& stats, const Stats& other);
void Print(const char* label, const Stats& stats);

} // namespace GcnV2::Plan
