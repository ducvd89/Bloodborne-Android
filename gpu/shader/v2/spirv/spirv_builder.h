// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: internals of the SPIR-V builder. The class is deliberately one
// object per program: type, constant and value caches must not leak between modules, and every
// failure carries the machine opcode or the memory kind that was outside the first slice.
#pragma once

#include <array>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <sirit/sirit.h>

#include "shader/abi_v2/bindless.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2::Inject {
struct Program;
}

namespace GcnV2::Spirv {
inline constexpr u32 ContinueKey = 0xFFFFFFFEu;
inline constexpr u32 EntryKey = 0xFFFFFFFDu;
/// A deferred phi entry that names a split merge block: the key carries the split header.
inline constexpr u32 SplitKeyBase = 0xFFFF0000u;
/// GCN has eight clip and eight cull distances; the old frontend declares the built-in arrays
/// with this size and zero-initializes them, so unwritten elements cannot cull by garbage.
inline constexpr u32 MaxDistanceOutputs = 8;

/// BB_V2_READY_TYPED_SPEC: the translation-time format of one typed or formatted element. The
/// module key already names it (BufferFormatsState/TableFormatsState for a V#'s format, the
/// instruction for MTBUF, VertexStageHash for a pulled attribute's), so a decoder built from
/// these constants yields the same values as the runtime decoder. dfmt/nfmt are the raw GCN
/// bits (PackedWidths and the number conversion switch on them); dst_sel is the packed DST_SEL
/// the old path applies.
struct ReadyTypedFormat {
    u32 dfmt = 0;
    u32 nfmt = 0;
    u32 dst_sel = 0;
    bool vertex_defaults = false;
    /// A pulled vertex attribute's DST_SEL is the draw's V# word 3, which VertexStageHash does
    /// not name: the folded decoder keeps that one select chain dynamic.
    bool dynamic_dst_sel = false;

    [[nodiscard]] u64 Key() const noexcept {
        return u64(dfmt) | (u64(nfmt) << 8) | (u64(dst_sel) << 16) |
               (u64(vertex_defaults) << 28) | (u64(dynamic_dst_sel) << 29);
    }
    bool operator==(const ReadyTypedFormat&) const noexcept = default;
};

/// Component bit widths per raw GCN buffer data format, X in the low byte (X at the low bits of
/// the element, as LayoutOf in spirv_buffer_format.cpp). 0 for formats outside the decoded set.
/// raw 11_11_10 and 10_10_10_2 keep the widths of their Vulkan remaps; the caller passes the
/// remapped DST_SEL the old path applies to them.
[[nodiscard]] constexpr u32 ReadyTypedPackedWidths(u32 dfmt) noexcept {
    switch (dfmt) {
    case 1: return 0x00000008u;  // 8
    case 2: return 0x00000010u;  // 16
    case 3: return 0x00000808u;  // 8_8
    case 4: return 0x00000020u;  // 32
    case 5: return 0x00001010u;  // 16_16
    case 6: return 0x000A0B0Bu;  // 10_11_11: x 11, y 11, z 10
    case 7: return 0x000A0B0Bu;  // 11_11_10 (Vulkan 10_11_11's reversed order)
    case 8: return 0x020A0A0Au;  // 10_10_10_2 (Vulkan 2_10_10_10's reversed order)
    case 9: return 0x020A0A0Au;  // 2_10_10_10: x 10, y 10, z 10, w 2
    case 10: return 0x08080808u; // 8_8_8_8
    case 11: return 0x00002020u; // 32_32
    case 12: return 0x10101010u; // 16_16_16_16
    case 13: return 0x00202020u; // 32_32_32
    case 14: return 0x20202020u; // 32_32_32_32
    default: return 0;
    }
}

/// The component bit width of a raw data format (X in the low byte of ReadyTypedPackedWidths).
[[nodiscard]] constexpr u32 ReadyTypedWidth(u32 dfmt, u32 component) noexcept {
    return (ReadyTypedPackedWidths(dfmt) >> (component * 8)) & 0xFFu;
}

enum class Basic : u8 {
    Bool,
    U8,
    U16,
    I16,
    U32,
    I32,
    U64,
    I64,
    F16,
    F32,
    F64,
};

/// The interpolation decorations of a fragment input. The old backend derives them from the
/// barycentric VGPR a V_INTERP_P2 reads (vector_interpolation.cpp, InterpolationOf); the barycentric
/// kinds map to these two qualifiers. PerVertex is a host with explicit per-vertex attribute
/// access (ExplicitInterpAMD or PerVertexKHR): the input is an array of three vertices' values.
enum class InterpPrimary : u8 {
    Smooth,
    NoPerspective,
    Flat,
    PerVertex,
};
enum class InterpAux : u8 {
    None,
    Centroid,
    Sample,
};

/// The barycentric attribute a fragment prologue VGPR holds (the old frontend's
/// IterateBarycentrics order).
enum class BaryKind : u8 {
    Smooth,
    SmoothCentroid,
    SmoothSample,
    NoPersp,
    NoPerspCentroid,
    NoPerspSample,
    PullModel,
    LineStipple,
};

class Builder {
public:
    Builder(const Ir::Program& program, const Cfg::Program& cfg,
            const Cfg::Dominators& dominators, const Cfg::Tree& tree, const Plan::Plan& plan,
            Stage stage, u64 program_hash, const VertexExportMap* exports, u32 subgroup_size,
            const ComputeInfo* compute, const GeometryInfo* geometry,
            const TessellationInfo* tess, u32 user_data_binding, u32 user_data_mask,
            bool user_data_vertex, bool buffer_offsets, const VertexStageInfo* vertex,
            const FragmentStageInfo* fragment, const FloatModes* float_modes,
            const Inject::Program* injection = nullptr,
            const BindlessInfo* bindless = nullptr, bool table = false,
            bool table_draw_id = false, const ReadyInfo* ready = nullptr,
            Plan::VsRole vs_role = Plan::VsRole::Unknown,
            const Plan::UpscaleHints* upscale = nullptr);

    [[nodiscard]] bool Run(std::vector<u32>& out, Error* error);

private:
    // ---------------------------------------------------------------------------------------
    // Types, constants and values.
    // ---------------------------------------------------------------------------------------
    Sirit::Id T(Basic basic);
    Sirit::Id Vec(Sirit::Id component, u32 count);
    Sirit::Id Ptr(spv::StorageClass storage, Sirit::Id type);
    Sirit::Id TypeOf(Ir::Type type);
    Sirit::Id SignedTypeOf(Ir::Type type);
    Sirit::Id Undef(Sirit::Id type);
    Sirit::Id ConstInt(Sirit::Id type, u64 bits);
    Sirit::Id ConstU32(u32 value);
    Sirit::Id ConstU64(u64 value);
    Sirit::Id SpecConstantU32(u32 spec_id);
    Sirit::Id ConstBool(bool value);
    Sirit::Id ConstF32(float value);
    /// Integer add/multiply with the translation-time constants folded: an address built from
    /// immediates stays one OpConstant, so the access chain names a constant index (the old
    /// backend's form, which the driver combines into vector loads).
    Sirit::Id AddU32(Sirit::Id left, Sirit::Id right);
    Sirit::Id MulU32(Sirit::Id left, Sirit::Id right);
    /// The bits of a u32 constant emitted by this builder.
    bool WordConstant(Sirit::Id value, u32& bits) const;
    /// The bits of any integer or float constant emitted by this builder, with its width.
    bool ConstantOf(Sirit::Id value, u64& bits, u32& width) const;
    /// The push-data slot of a user-data SGPR, when the stage's push block carries it.
    bool UserDataSlot(u32 index, u32& slot) const;
    /// A user-data dword: the push constant when the slot exists, the flattened record otherwise.
    Sirit::Id UserDataWord(u32 index);
    bool CheckReady();
    /// True if an entry SSA value flows into any non-copy/bitcast instruction or branch mask.
    [[nodiscard]] bool EntryReachesLiveInst(u32 entry_id) const;
    void DeclareReadyReader();
    /// BB_V2_READY_PAGE_CACHE: the entry block's page cache (page id and its resolved base);
    /// declared after the entry label, before any instruction that reads guest memory.
    void DeclareReadyCache();
    /// BB_V2_READY_SRT_DIRECT: the entry block's eight scratch dwords a wide read fills inside
    /// its two arms (a Function OpVariable must be in the function's first block).
    void DeclareReadyWide();
    /// BB_V2_READY_TSHARP_INDEX (spirv_ready_index.cpp): per-slot index pickers declared with
    /// the other Ready helpers, because SPIR-V function definitions cannot nest.
    void DeclareReadyIndexPick();
    Sirit::Id ReadyIndexPick(u32 slot, bool sampler, const std::vector<Sirit::Id>& sharp);
    /// The lazy picker (BB_V2_READY_LAZY_SHARP): no sharp parameters, the pushed index or
    /// ReadyNoIndex. The caller branches to the hash lookup with the descriptor words only on
    /// the fallback path.
    [[nodiscard]] bool ReadyIndexPickLazy() const noexcept {
        return ready_ != nullptr && ready_->lazy_sharp && ready_->tsharp_index && !ready_->verify;
    }
    /// BB_V2_READY_LAZY_SHARP: result ids of descriptor S_LOADs that no use outside one image's
    /// T#/S# operands reads; deferred to the first use (the image's fallback branch).
    void PrepareLazySharpLoads();
    void EmitLazySharpValue(u32 id);
    /// A descriptor word shared by several images' T#/S# operands: each fallback arm re-emits
    /// the scalar load and uses its own copy (no value crosses a branch).
    Sirit::Id EmitLazySharpDupValue(u32 id);
    /// The uniform-index check: every sharp operand is statically wave uniform (SGPR-derived).
    [[nodiscard]] bool ReadySharpUniform(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                         bool sampler) const;
    /// BB_V2_READY_UNIFORM_INDEX: the picked T#/S# index through the subgroup's first lane.
    Sirit::Id ReadyIndexUniform(Sirit::Id index);
    void DeclareReadyIndexScratch();
    /// BB_V2_READY_TYPED (spirv_ready_typed.cpp): the runtime data/number format and DST_SEL
    /// decoder shared by Ready typed buffer loads and BB_V2_READY_VERTEX_PULL.
    bool NeedsReadyTyped() const;
    void DeclareReadyTyped();
    Sirit::Id ReadyTypedLayoutCall(Sirit::Id v3, Sirit::Id override_fmt);
    Sirit::Id ReadyTypedElement(const std::array<Sirit::Id, 4>& sharp, Sirit::Id offset,
                                Sirit::Id readable, Sirit::Id override_fmt, Sirit::Id dst_sel,
                                bool vertex_defaults, Sirit::Id flat_base_bda = {},
                                Sirit::Id buffer_size = {},
                                const ReadyTypedFormat* spec = nullptr);
    /// BB_V2_READY_TYPED_SPEC: the translation-time format of one typed/formatted element, or
    /// false when only the descriptor/draw time knows it (the generic decoder then runs).
    [[nodiscard]] bool ReadyTypedFormatForMem(u32 mem_index, ReadyTypedFormat& out) const;
    [[nodiscard]] bool ReadyTypedPulledFormat(const PulledVertexAttribute& attr,
                                              ReadyTypedFormat& out) const;
    /// Emits one ready_typed_element: a format-specialized body when `spec` is set, the generic
    /// runtime decoder otherwise.
    void EmitReadyTypedElement(const ReadyTypedFormat* spec);
    Sirit::Id ReadyTypedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                             const Plan::BufferFormat& format, u32 element_bytes);
    /// BB_V2_READY_FORMATTED: a BUFFER_LOAD_FORMAT_* read whose dfmt/nfmt and DST_SEL are the
    /// draw's V#[3] (decoded at run time, no translation-time format).
    Sirit::Id ReadyFormattedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    /// BB_V2_READY_VERTEX_PULL (spirv_vertex_pull.cpp): the fetch decoder function, and one
    /// pulled attribute's component (the V# read and the call cached per attribute).
    void DeclareVertexPull();
    /// BB_V2_READY_TYPED_SPEC: one pulled-vertex decoder for a known attribute format (`spec`
    /// null: the generic runtime decoder).
    void EmitVertexPull(const ReadyTypedFormat* spec);
    [[nodiscard]] Sirit::Id ReadyVertexPullFn(const ReadyTypedFormat* spec) const;    Sirit::Id PulledVertexComponent(u32 attribute, u32 component);
    Sirit::Id ReadyPush();
    Sirit::Id ReadyPushWord(u32 member);
    /// BB_V2_GPU_FLAT_PREP: one word of the compact pass block (0..3 are floats, 4..12 u32),
    /// the row BDA computed from the pushed base and draw id, and a word of that row.
    Sirit::Id ReadyCompactWord(u32 member);
    Sirit::Id ReadyRowBdaInline();
    Sirit::Id ReadyRowWord(u32 byte_offset);
    Sirit::Id ReadyZeroBda();
    Sirit::Id ReadyRead(Sirit::Id address, u32 bytes = 4, bool uniform = false);
    /// BB_V2_READY_SRT_DIRECT: `words` consecutive dwords at `address`, one 16-byte vector load
    /// per 16-byte chunk when the address is 16-aligned (a chunk never crosses a page), the
    /// per-dword reader otherwise. Returns the raw words; the caller applies its range check.
    std::array<Sirit::Id, 8> ReadyReadWide(Sirit::Id address, u32 words, bool uniform = false);
    /// BB_V2_READY_FLAT_ROOTS: the Function OpVariables the flat reads keep their answers in
    /// (declared with the other entry-block variables, before any store).
    void DeclareReadyFlat();
    /// The entry-block prologue: the pushed row's BDA and, behind its non-zero guard, the
    /// resolved root BDAs and V# slots the module reads. Run after DeclareReadyCache (its
    /// stores must follow every OpVariable of the block).
    void EmitReadyFlatPrologue();
    /// The dense V# ordinal of a plan slot (the pipeline's TableBufferIndex order), or -1.
    [[nodiscard]] int ReadyBufferOrdinal(u32 slot) const;
    /// The root SRT pair the instruction reads, or -1 (the RootSpans admission form).
    [[nodiscard]] int ReadyRootIndex(const Ir::Inst& inst, const Ir::MemInfo& mem) const;
    /// The 2nd-level nested SRT slot the instruction reads, or -1.
    [[nodiscard]] int ReadyNestedSrtIndex(const Ir::Inst& inst, const Ir::MemInfo& mem) const;
    /// The device address of the plan slot's V# range when the pushed slot is the instruction's
    /// own sharp (d0 and the base's high byte match), 0 otherwise; `max_bytes_out` receives the
    /// CPU-resolved byte span encoded in d1_tag.
    Sirit::Id ReadyFlatBufferBda(u32 ordinal, Sirit::Id d0, Sirit::Id d1,
                                 Sirit::Id* max_bytes_out = nullptr,
                                 Sirit::Id* nonzero_out = nullptr);
    Sirit::Id ReadyBufferSize(Sirit::Id d1, Sirit::Id records);
    Sirit::Id ReadyEffectiveSize64(Sirit::Id size, Sirit::Id flat_max);
    /// `words` dwords at `byte_offset` of a resolved root: the flat read behind the root's
    /// non-zero guard, the page-table reader (and, in verify, its comparison) otherwise.
    std::array<Sirit::Id, 8> ReadyRootWords(u32 root, u32 byte_offset, u32 words, Sirit::Id address,
                                            bool uniform);
    /// One dword at `byte_offset` of a resolved root (the scalar S_LOAD path).
    Sirit::Id ReadyRootWord(u32 root, u32 byte_offset, Sirit::Id address, bool uniform);
    /// `words` dwords at `byte_offset` of a resolved 2nd-level nested SRT slot.
    std::array<Sirit::Id, 8> ReadyNestedWords(u32 slot, u32 byte_offset, u32 words,
                                              Sirit::Id address, bool uniform);
    /// One dword at `byte_offset` of a resolved 2nd-level nested SRT slot.
    Sirit::Id ReadyNestedWord(u32 slot, u32 byte_offset, Sirit::Id address, bool uniform);
    std::array<Sirit::Id, 8> ReadyFlatPtrWords(Sirit::Id bda_var, u32 byte_offset, u32 words,
                                               Sirit::Id address, bool uniform);
    Sirit::Id ReadyFlatPtrWord(Sirit::Id bda_var, u32 byte_offset, Sirit::Id address, bool uniform);
    /// `words` dwords at `byte_offset` of a resolved V#: the flat read of a whole run behind one
    /// guard (a uvec4 load per 4-byte-aligned chunk), the per-word page-table reader otherwise
    /// (and, in verify, as the comparison). Empty when the instruction's V# has no flat slot.
    std::array<Sirit::Id, 16> ReadyFlatBufferWords(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                                   Sirit::Id byte_offset, u32 words,
                                                   bool uniform);
    /// BB_V2_READY_FLAT_ROOTS verify: atomicAdd(flat_mismatch_count) when `cond` holds.
    void ReadyFlatMismatch(Sirit::Id cond);
    /// One SRT load's words: the user-data table pointer plus the instruction's byte offset.
    /// Empty when the instruction has no address or the run is outside the wide reader.
    std::array<Sirit::Id, 8> ReadySrtWords(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                           Sirit::Id offset, u32 words, bool uniform = false);
    /// One 16-byte-aligned page-table read (ready_read_vec16): one walk and one uvec4 load.
    Sirit::Id ReadyReadVec(Sirit::Id address, bool uniform = false);
    /// A 16-byte descriptor's four dwords from the guest page table. Two chunk reads move the
    /// same bits as four per-word reads with at most two page walks (one when the reader is not
    /// emitted); the address is SGPR state, so a uniform read stays uniform.
    std::array<Sirit::Id, 4> ReadyReadSharpWords(Sirit::Id table, u32 dword_offset);
    /// BB_V2_READY_UNIFORM_READS: the subgroup's first lane's `value` (spirv_ready_uniform.cpp).
    /// A scalar S_LOAD address and data are wave uniform; broadcasting them lets the driver use
    /// its scalar (SGPR) path instead of one divergent load and branch per fragment.
    Sirit::Id ReadyUniform(Sirit::Id value);
    /// BB_V2_READY_UNIFORM_FLAT: the subgroup's first lane's `value` for a value the prologue
    /// knows is wave uniform (a flat row's root BDA or V# slot). Unlike ReadyUniform it does
    /// not depend on BB_V2_READY_UNIFORM_READS.
    Sirit::Id ReadyBroadcast(Sirit::Id value);
    /// One 4-byte-aligned word through the page cache (cache hit: no page-table load).
    Sirit::Id ReadyCachedWord(Sirit::Id address);
    /// BB_V2_READY_PAGE_CACHE: the resolved physical base of `address`'s page, 0 when the page is
    /// outside the window or not mapped. The walk runs only on a cache miss. `relative` is the
    /// caller's `address - PageTableBase` when it already has one (keeps the off path one OpISub).
    Sirit::Id ReadyCachedBase(Sirit::Id address, Sirit::Id relative = {});
    /// The dword at the 4-byte-aligned `address` through an already resolved page `base`; a zero
    /// base (the walk found nothing) reads as zero. `relative` as in ReadyCachedBase.
    Sirit::Id ReadyWordAt(Sirit::Id base, Sirit::Id address, Sirit::Id relative = {});
    /// The value requested at a byte offset `shift` of two consecutive aligned dwords (the low
    /// one at the address, the high one at address+4).
    Sirit::Id CombineDwords(Sirit::Id low, Sirit::Id high, Sirit::Id shift);
    /// Emits the if that refreshes the cache when `page` is not the cached one; returns the
    /// physical page base for `address` (0 when the page is not mapped).
    Sirit::Id ReadyPageBase(Sirit::Id address, Sirit::Id page, Sirit::Id cached);
    Sirit::Id ReadyLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                        Sirit::Id offset, u32 bytes = 4);
    Sirit::Id ReadyLoadImage(const Ir::Inst& inst, const Ir::MemInfo& mem, u32 slot,
                             Sirit::Id image_type);
    Sirit::Id ReadyLoadSampler(const Ir::Inst& inst, const Ir::MemInfo& mem, u32 slot);
    Sirit::Id ReadyPointer(Sirit::Id low, Sirit::Id high);
    /// BB_V2_READY_BDA_CONST: `type` at the physical `address`, read through a one-member
    /// Block with NonWritable (the driver may then use a constant/scalar load); without the
    /// flag the old convert-and-load pair stays byte for byte.
    Sirit::Id ReadyBdaLoad(Sirit::Id type, Sirit::Id address, u32 alignment,
                           bool force_non_writable = false);
    Sirit::Id As(Sirit::Id value, Sirit::Id type);
    Sirit::Id NoteType(Sirit::Id value, Sirit::Id type);
    Sirit::Id SpvTypeOf(Sirit::Id value) const;
    /// The type is `basic`, without declaring `basic` (bbport: see spirv_generate.cpp).
    [[nodiscard]] bool IsDeclared(Sirit::Id type, Basic basic) const;
    u32 BasicWidth(Sirit::Id type) const;
    Sirit::Id AsU32(Sirit::Id value);
    Sirit::Id AsI32(Sirit::Id value);
    Sirit::Id AsU64(Sirit::Id value);
    Sirit::Id AsI64(Sirit::Id value);
    Sirit::Id AsF32(Sirit::Id value);
    Sirit::Id AsF64(Sirit::Id value);
    Sirit::Id AsF16(Sirit::Id value);
    Sirit::Id BoolToU32(Sirit::Id value);
    Sirit::Id U32ToBool(Sirit::Id value);

    Sirit::Id Value(u32 id);
    Sirit::Id ValueOrUndef(u32 id);
    void SetValue(u32 id, Sirit::Id spv, Sirit::Id type);
    void MaterializeEntry(u32 id);
    Sirit::Id EntryValueOfVar(u32 var, Ir::Type type);

    // ---------------------------------------------------------------------------------------
    // Program-level checks, control flow, resources and stages.
    // ---------------------------------------------------------------------------------------
    [[nodiscard]] bool CheckSupported();
    [[nodiscard]] bool CollectControl(const Cfg::Node& node);
    [[nodiscard]] bool DeclareResources();
    bool Fail(std::string reason, std::string detail = {});
    [[nodiscard]] bool AluSupported(Ir::Op op) const;
    [[nodiscard]] bool MemorySupported(const Ir::Inst& inst, const Ir::MemInfo& mem);

    /// Adds a block label and advances the epoch the per-label memo (LaneBit, SubgroupLane)
    /// uses: a value defined in one branch does not dominate a later sibling.
    void AddLabel(Sirit::Id label);
    Sirit::Id ExitLabel();
    Sirit::Id CfgLabel(u32 cfg_block);
    /// The block's entry label, or the merge label of the last EXEC guard opened in it: after a
    /// guard, that merge (not the entry label) is the predecessor of every successor block.
    Sirit::Id BlockExit(u32 cfg_block);
    Sirit::Id BranchTarget(u32 from_cfg, u32 to_cfg);
    [[nodiscard]] bool IsLoopHeader(u32 cfg_block) const;
    Sirit::Id ContinueLabel(u32 header);
    void EnsureSplitMerge(u32 header);
    u32 MergeOf(u32 header) const;
    Sirit::Id MergeLabel(u32 header);
    /// The merge of a split loop header's own If (distinct from the loop merge).
    Sirit::Id SelectionMergeLabel(u32 header);
    Sirit::Id RealLabel(u32 from_cfg, u32 to_cfg);
    u32 SplitRedirectHeader(u32 from_cfg, u32 to_cfg);
    u32 EnclosingSplit(u32 header) const;
    void EmitSplitMerges(u32 merge_cfg);
    void EmitSplitMerge(u32 header);
    void EmitSplitMergesInOrder(std::vector<u32> headers);
    void EmitDeferredSplitMerges();
    [[nodiscard]] bool DeferredSplit(u32 header) const;
    void EmitContinueBlocks(u32 merge_cfg);
    void EmitContinuePhis(u32 header, Sirit::Id label);
    void EmitPhi(const Ir::Block& block, u32 phi_index, const Ir::Phi& phi);
    void EmitPhis(const Ir::Block& block);
    void EmitTerminator(const Ir::Block& block);
    void PatchPhis();
    /// The whole-function state machine (irreducible or non-single-entry flow): a loop whose
    /// body switches on a per-invocation state variable. Values that cross a block boundary
    /// (including every phi) live in Function variables because the switch makes every case a
    /// successor of the dispatch block, not of the block that defined the value.
    void CollectStateMachineSpills();
    void DeclareStateMachine();
    void EmitStateMachinePhis(const Ir::Block& block);
    void EmitStateMachineTerminator(const Ir::Block& block);
    u32 StateOf(u32 cfg_block) const;
    Sirit::Id BranchCondition(const Ir::Block& block);

    // ---------------------------------------------------------------------------------------
    // Instructions.
    // ---------------------------------------------------------------------------------------
    [[nodiscard]] bool EmitBlock(const Ir::Block& block);
    [[nodiscard]] bool EmitInst(const Ir::Block& block, const Ir::Inst& inst);
    [[nodiscard]] bool EmitAlu(const Ir::Block& block, const Ir::Inst& inst);
    [[nodiscard]] bool EmitAluInt(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type);
    [[nodiscard]] bool EmitAluFloat(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type);
    [[nodiscard]] bool EmitAluCompare(const Ir::Inst& inst, std::span<const u32> args,
                                      Sirit::Id type);
    [[nodiscard]] bool EmitAluBit(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type);
    [[nodiscard]] bool EmitAluLane(const Ir::Inst& inst, std::span<const u32> args, Sirit::Id type);
    [[nodiscard]] bool EmitAluConvert(const Ir::Inst& inst, std::span<const u32> args,
                                      Sirit::Id type);
    [[nodiscard]] Sirit::Id FoldAluConst(Ir::Op op, Sirit::Id type, Sirit::Id left,
                                         Sirit::Id right);
    [[nodiscard]] bool EmitMemory(const Ir::Block& block, const Ir::Inst& inst,
                                  const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitExport(const Ir::Block& block, const Ir::Inst& inst,
                                  const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitInterp(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitScalarLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitBufferLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitBufferStore(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitRingStore(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitLocalStore(const Ir::Inst& inst, const Ir::MemInfo& mem);
    /// MTBUF's own format or the formatted buffer's V# format; false when the V# was not
    /// resolved for this draw (the caller then refuses with buffer_form).
    [[nodiscard]] bool FormatOfMem(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                   Plan::BufferFormat& format, std::string& detail);
    [[nodiscard]] bool EmitFormattedBufferLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                               const Plan::BufferFormat& format);
    /// BB_V2_READY_FORMATTED: the same load without a translation-time format, through the
    /// shared runtime decoder.
    [[nodiscard]] bool EmitReadyFormattedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitFormattedBufferStore(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                                const Plan::BufferFormat& format);
    [[nodiscard]] bool EmitGeometryLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitGeometryStore(const Ir::Inst& inst, const Ir::MemInfo& mem);
    Sirit::Id LoadSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id byte_address,
                           u32 bytes);
    [[nodiscard]] bool StoreBufferDword(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                        Sirit::Id byte_address, Sirit::Id value);
    [[nodiscard]] bool StoreSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                     Sirit::Id byte_address, u32 bytes, Sirit::Id value);
    /// A store under a narrowed EXEC writes only for the lanes the mask names: SPIR-V has no
    /// per-lane execution mask, so the store(s) go into a selection on the lane's bit. The
    /// register writeback is masked differently (LaneSelect), so this is the memory half.
    /// Returns false when the mask operand is missing; `merge` is zero when no guard was opened.
    /// `body` and `from` (optional) receive the guard's then block and the block it branched
    /// from, so an atomic can merge its old value back through a phi with zero for the lanes
    /// that did not run it.
    [[nodiscard]] bool BeginExecGuard(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                      Sirit::Id& merge, Sirit::Id* body = nullptr,
                                      Sirit::Id* from = nullptr);
    /// Combined EXEC + arbitrary predicate guard (e.g. V2Table bounds check `in_range`).
    /// Opens a selection branch whenever either `mem.exec_arg != Ir::NoArg` or `extra_cond` is
    /// provided; refuses `table_loop_store` if an unconditional table bounds guard lands in a
    /// loop header so the pipeline can fall back to set-0 descriptors.
    [[nodiscard]] bool BeginStoreGuard(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                       Sirit::Id extra_cond, Sirit::Id& merge,
                                       Sirit::Id* body = nullptr, Sirit::Id* from = nullptr);
    void EndExecGuard(Sirit::Id merge);
    /// Closes the guard and returns the atomic's old value for the active lanes, zero for the
    /// others, through an OpPhi in the merge block. Without a guard, `value` is returned as is.
    Sirit::Id EndExecGuardValue(Sirit::Id merge, Sirit::Id body, Sirit::Id from, Sirit::Id value);
    Sirit::Id ReadComponentConversion(Sirit::Id value, Gcn::NumberConversion conversion);
    Sirit::Id WriteComponentConversion(Sirit::Id value, Gcn::NumberConversion conversion);
    Sirit::Id UfloatToF32(u32 mantissa_bits, Sirit::Id bits);
    Sirit::Id F32ToUfloat(u32 mantissa_bits, Sirit::Id value);
    [[nodiscard]] bool EmitBufferAtomic(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitSharedAtomic(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitDataAppend(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitDataConsume(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitDataShareCounter(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                            bool append);
    struct ImageCtx {
        u32 slot = 0;
        const Plan::Resource* resource = nullptr;
        const ImageSpecialization* spec = nullptr;
        bool arrayed = false;
        u32 mods = 0;
        Sirit::Id coordinate{};
        Sirit::Id sampled_type{};
        Sirit::Id image_type{};
        Sirit::Id image{};
    };
    struct ImageOffset {
        Sirit::Id value{};
        bool constant = false;
    };
    [[nodiscard]] bool EmitImage(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitImageQuery(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                      const ImageCtx& ctx);
    [[nodiscard]] bool EmitImageSampleOrGather(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                               const ImageCtx& ctx);
    [[nodiscard]] bool EmitImageGather(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                       const ImageCtx& ctx, Sirit::Id sampled,
                                       Sirit::Id sample_coordinate, const ImageOffset& offset,
                                       bool has_offset, bool force_degamma, bool float_samples,
                                       bool no_conversion);
    [[nodiscard]] bool EmitImageSample(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                       const ImageCtx& ctx, Sirit::Id sampled,
                                       Sirit::Id sample_coordinate, const ImageOffset& offset,
                                       bool has_offset, bool force_degamma, bool float_samples,
                                       bool no_conversion);
    [[nodiscard]] bool EmitImageLoadStore(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                          const ImageCtx& ctx);
    [[nodiscard]] Sirit::Id LoadSampledImage(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                             const ImageCtx& ctx, u32& sampler_slot);
    [[nodiscard]] ImageOffset ParseImageOffset(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                               const ImageSpecialization* spec, u32 offset_index);
    [[nodiscard]] Sirit::Id ScaleUnnormalizedCoord(const ImageCtx& ctx, Sirit::Id coordinate);
    void ExtractImageDmask(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id vec,
                           Sirit::Id sampled_type, const ImageSpecialization* word_spec);
    /// IR::MemKind::ImageAtomic: OpImageTexelPointer on a storage image with a concrete
    /// format, then the OpAtomic* the GCN mnemonic names.
    [[nodiscard]] bool EmitImageAtomic(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitShared(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitSwizzle(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitBarrier();
    [[nodiscard]] bool EmitTessShared(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitHullFactorStore(const Ir::Inst& inst, const Ir::MemInfo& mem);

    // ---------------------------------------------------------------------------------------
    // Tessellation: the constants-folding address evaluator and the patch interface.
    // ---------------------------------------------------------------------------------------
    [[nodiscard]] bool TessPassthrough() const;
    [[nodiscard]] u32 TessPatchSize() const;
    [[nodiscard]] u32 TessNumAttributes() const;
    [[nodiscard]] u32 TessInputAttributes() const;
    /// Which LDS region an address reaches, as the old frontend's RegionBaseWalker decides it by
    /// the region-base constants (HsNumPatch/HsOutputBase weight one, PatchConstBase two).
    enum class TessRegion : u8 { Input, Output, Patch };
    [[nodiscard]] TessRegion TessRegionOf(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool TessFindConstants(u32 value);
    [[nodiscard]] bool TessConstantDword(u32 index, u32& bits) const;
    [[nodiscard]] bool TessFold(u32 value, u32& bits, u32 depth = 0) const;
    [[nodiscard]] bool TessFoldAddress(u32 value, u32& bits);
    /// Whether an address value is the entry SGPR the draw put VGT_TF_MEMORY_BASE in.
    [[nodiscard]] bool TessFactorBuffer(u32 value) const;
    /// BB_V2_READY_GEOM_TESS: aux slot index in ReadyMultiStageFlatArgs (0=HS, 1=DS, 2=GS, -1=none).
    [[nodiscard]] int ReadyAuxSlot() const noexcept {
        switch (stage_) {
        case Stage::Hull:
            return 0;
        case Stage::Domain:
            return 1;
        case Stage::Geometry:
            return 2;
        default:
            return -1;
        }
    }
    [[nodiscard]] bool IsAuxReadyStage() const noexcept {
        return ReadyAuxSlot() >= 0;
    }
    [[nodiscard]] bool IsLoweredStageInst(const Ir::Inst& inst, const Ir::MemInfo& mem) const;
    Sirit::Id TessAddressValue(u32 value);
    [[nodiscard]] bool TessAddress(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                   Sirit::Id& value, bool& constant, u32& bits);
    [[nodiscard]] bool TessAccessConstant(u32 offset, TessRegion region, bool store,
                                          Sirit::Id value, Sirit::Id& loaded);
    [[nodiscard]] bool TessAccessDynamic(Sirit::Id address, TessRegion region, bool store,
                                         Sirit::Id value, Sirit::Id& loaded);
    [[nodiscard]] bool TessWriteFactor(u32 index, Sirit::Id value);
    [[nodiscard]] bool EmitHullCopy();
    Sirit::Id TessInputVar();
    Sirit::Id TessOutputVar();
    Sirit::Id TessPatchVar(u32 attribute, bool output);
    Sirit::Id TessCoordVar();
    Sirit::Id TessPrimitiveIdVar();
    Sirit::Id TessInvocationIdVar();
    Sirit::Id TessLevelOuterVar();
    Sirit::Id TessLevelInnerVar();

    Sirit::Id BufferAddress(const Ir::Inst& inst, const Ir::MemInfo& mem);
    Sirit::Id BufferStride(u32 slot);
    /// Shader::PushData::buf_offsets[slot] (the byte offset below the storage alignment).
    Sirit::Id BufferOffset(u32 slot);
    /// That offset for the buffer a memory node addresses (zero for every other kind).
    Sirit::Id NodeBufferOffset(const Ir::Inst& inst);
    static constexpr u32 BufferOffsetDwords = 10; ///< PushData::buf_offsets is 40 bytes
    Sirit::Id LoadWord(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id byte_address);
    /// The dword index of a byte address (a constant address folds to a constant index).
    Sirit::Id WordIndex(Sirit::Id byte_address);
    /// The plain storage-buffer binding a word access reads through, when it has one: not the
    /// Ready reader, not the page table, not a Set 2 entry. `false` keeps the per-word reader.
    /// A plain access is one access chain into the buffer's dword array.
    [[nodiscard]] bool PlainWordBuffer(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                       Sirit::Id& buffer);
    /// One dword of a plain storage buffer at a dword index.
    Sirit::Id LoadWordAt(Sirit::Id buffer, Sirit::Id index);
    /// BB_LAYER_MEMORY: whether a plan Buffer slot is paged on this dispatch (the compute
    /// module reads the slot's 7-dword record and follows the BDA page table).
    [[nodiscard]] bool PagedSlot(u32 slot) const noexcept {
        return slot < paged_slots_.size() && paged_slots_[slot] != 0;
    }
    /// The slot of the buffer a memory node addresses, or Plan::NoSlot.
    [[nodiscard]] u32 MemSlot(const Ir::Inst& inst) const noexcept {
        return inst.imm < plan_.node_slots.size() ? plan_.node_slots[inst.imm]
                                                  : Plan::NoSlot;
    }
    /// The paged read of one dword: the page table entry of the guest address the record's
    /// base and the access offset name, zero when the access is out of range or unmapped.
    Sirit::Id PagedLoadWord(const Ir::Inst& inst, u32 slot, Sirit::Id byte_address);
    /// The paged store of one dword, to the guest mirror as well when the dispatch runs the
    /// buffer copy shader. Out-of-range and unmapped stores go to the record's trash address.
    void PagedStoreWord(u32 slot, Sirit::Id byte_address, Sirit::Id value,
                        bool guest_write);
    /// The page table as the module reads it: a storage buffer of dword pairs (u64 entries).
    Sirit::Id BdaPageTableVar();
    /// The seven dwords of a paged slot's record (base, size, write, trash, table_start).
    Sirit::Id PagedRecordWord(u32 slot, u32 word);
    /// BB_V2_TABLE: a plan buffer read through the row's {u64 address; u32 size; u32 pad} entry,
    /// with the element's byte offset bounds-checked against the size (out of range reads zero).
    [[nodiscard]] bool UsesTableBuffer(u32 slot) const noexcept {
        return table_ && slot != Plan::NoSlot && slot < plan_.resources.size() &&
               plan_.resources[slot].kind == Plan::ResourceKind::Buffer && !PagedSlot(slot);
    }
    Sirit::Id LoadTableWord(u32 slot, Sirit::Id byte_address);
    Sirit::Id LoadTableSubDword(u32 slot, Sirit::Id byte_address, u32 bytes);
    Sirit::Id TableRangePointer(u32 slot, Sirit::Id byte_address, u32 bytes, Sirit::Id elem_type,
                                Sirit::Id& in_range, bool require_dword_aligned = false);
    /// The dense index of a plan buffer slot among the plan's buffers (the row's entry order).
    [[nodiscard]] u32 TableBufferIndex(u32 slot) const;
    /// The dense index of a plan buffer slot among the plan's Buffer resources: the
    /// PushData::buf_offsets byte (BufferOffset) and the binders count buffers, not plan slots.
    [[nodiscard]] u32 BufferOrdinal(u32 slot) const;
    Sirit::Id ImageCoordinate(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                              const ImageSpecialization* spec, bool integer, u32 base,
                              bool cube_sample);
    Sirit::Id LodValue(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                       const ImageSpecialization* spec);
    Sirit::Id LdsVar();
    Sirit::Id UnpackHalf(Sirit::Id bits, bool high);
    /// One 16-bit component of a compressed EXP pair, unpacked by the color target's export
    /// format (the draw's specialization constant): half, unorm or snorm. `direct`, when set,
    /// is the float the guest packed into this half: for an ABGR_FP16 target that value is the
    /// export's component (BB_V2_EXPORT_F16_DIRECT), and the unpack arm stays for the other
    /// formats behind the same specialization constant.
    Sirit::Id UnpackColor16(Sirit::Id bits, bool high, u32 mrt, Sirit::Id direct = {});
    std::vector<u32> MemResults(u32 mem_index);

    // ---------------------------------------------------------------------------------------
    // Interface and resources.
    // ---------------------------------------------------------------------------------------
    Sirit::Id BufferVar(u32 slot);
    Sirit::Id BufferStruct();
    /// The module's one `runtime array of u32`: Sirit's declaration cache hands the same id to
    /// every caller, so the ArrayStride decoration is emitted exactly once here.
    Sirit::Id DwordRuntimeArray();
    /// A view of a buffer binding with 1- or 2-byte elements, for sub-dword stores.
    Sirit::Id BufferElementStruct(u32 bytes);
    Sirit::Id BufferElementVar(u32 slot, u32 bytes);
    Sirit::Id ConstantVar(u32 root);
    u32 ConstantRoot(u32 value);
    Sirit::Id FallbackBuffer(u32 root);
    Sirit::Id FallbackImage(u32 root);
    Sirit::Id FallbackSampler(u32 root);
    Sirit::Id BufferForMem(const Ir::Inst& inst, const Ir::MemInfo& mem);
    Sirit::Id BufferForMemElements(const Ir::Inst& inst, const Ir::MemInfo& mem, u32 bytes);
    u32 DescriptorRoot(const Ir::Inst& inst, const Ir::MemInfo& mem);
    Sirit::Id UserDataVar();
    Sirit::Id ImageVar(u32 slot);
    Sirit::Id SamplerVar(u32 slot);
    /// The image/sampler of a plan slot: the per-slot descriptor (ABI v2) or the set-1 array
    /// element at the index the binder put into the push block (BB_V2_BINDLESS).
    Sirit::Id LoadImage(u32 slot, Sirit::Id image_type);
    Sirit::Id LoadSampler(u32 slot);
    u32 BindlessOrdinal(u32 slot, Plan::ResourceKind kind) const;
    /// The set-1 array of one image kind (created once per module) and of the samplers.
    Sirit::Id BindlessImageArray(::Shader::AbiV2::BindlessImageKind kind, Sirit::Id element);
    Sirit::Id BindlessSamplerArray(Sirit::Id element);
    Sirit::Id BindlessIndex(bool image, u32 ordinal);
    Sirit::Id ImageType(const Plan::Resource& resource);
    [[nodiscard]] const ImageSpecialization* ImageSpec(u32 slot) const noexcept {
        return slot < image_specs_.size() ? image_specs_[slot] : nullptr;
    }
    /// The sampler specialization of one plan Sampler slot: the two S# bits the old frontend
    /// folds into the program (unnormalized coordinates, software degamma).
    [[nodiscard]] const SamplerSpecialization* SamplerSpec(u32 slot) const noexcept {
        const std::vector<SamplerSpecialization>* specs =
            vertex_ != nullptr     ? &vertex_->samplers
            : fragment_ != nullptr ? &fragment_->samplers
            : compute_ != nullptr  ? &compute_->samplers
                                   : nullptr;
        return FindSamplerSpecialization(specs, slot);
    }
    [[nodiscard]] bool SamplerAppliesSceneMipBias(u32 slot) const noexcept {
        return ready_ != nullptr && slot < plan_.resources.size() &&
               ResourceAppliesSceneMipBias(plan_.resources[slot], ready_->scene_mip_bias,
                                           stage_ == Stage::Fragment, upscale_,
                                           ready_->smart_mip_bias);
    }
    /// The old frontend's ApplyForceDegamma (ir/reinterpret.h): RGB decoded from sRGB, alpha
    /// linear. The host returned the texel linear (a non-sRGB view), the program wants the
    /// decoded value (the old frontend's `force_degamma && fmt != Srgb`).
    Sirit::Id ForceDegamma(Sirit::Id vector);
    Sirit::Id DegammaChannel(Sirit::Id value);
    /// The four components `mapping` selects from `texel` (a Zero/One select is the constant of
    /// the image's component type): a storage image's T# swizzle applied in the module.
    std::array<Sirit::Id, 4> SelectStorageComponents(const std::array<Sirit::Id, 4>& texel,
                                                     const Gcn::CompMapping& mapping,
                                                     Sirit::Id component_type, bool integer);
    /// The sampled type of one image operation: float, uint or int texels.
    Sirit::Id ImageSampledType(const ImageSpecialization* spec);
    /// The VGPR bits of a sampled/fetched component: an integer texel is bitcast, as the old
    /// backend reads integer images into the float VGPRs, and a T# number conversion is applied
    /// first as the old frontend's ApplyReadNumberConversionVec4 does.
    Sirit::Id ImageResultBits(Sirit::Id value, const ImageSpecialization* spec);
    Sirit::Id VertexInputVar(u32 vgpr);
    /// The entry value of a vertex-class VGPR: an attribute the fetch shader loads, or the old
    /// prologue's vertex/instance id (v0..v3).
    Sirit::Id VertexInputValue(u32 vgpr);
    /// The entry value of a fragment VGPR: the old prologue's SPI_PS_INPUT_ADDR allocations
    /// (barycentrics, position, front face, ancillary, coverage). VGPRs the prologue leaves
    /// untouched are undef.
    Sirit::Id FragmentInputValue(u32 vgpr);
    /// The barycentric builtin of one allocated prologue VGPR, as SPI_PS_INPUT_ADDR maps it.
    Sirit::Id FragmentBarycentricValue(spv::BuiltIn builtin, u32 comp);
    /// The same value from SPV_KHR_fragment_shader_barycentric: BaryCoordKHR/BaryCoordNoPerspKHR
    /// (component + 1: the KHR builtin is a vec3), OpInterpolateAtCentroid/AtSample for the
    /// centroid/sample variants and FragCoord.w for the pull model, as the old backend's
    /// EmitGetAttribute does for a host without SPV_AMD_shader_explicit_vertex_parameter.
    Sirit::Id FragmentBarycentricKhr(BaryKind kind, u32 comp);
    /// One component of one vertex's value of a PerVertex fragment input (the old backend's
    /// GetAttribute(attribute, component, slot) on an array input).
    Sirit::Id PerVertexInputF32(u32 attr, u32 component, u32 vertex);
    /// The fragment stage's emulated clip distances: declares the Location 0 varying all other
    /// inputs are shifted past and demotes every invocation whose distance is negative (the old
    /// frontend's inject_clip_distance_attributes pass).
    [[nodiscard]] bool EmitFragmentClipDistances();
    /// Resolves the interpolation qualifiers of the fragment program's V_INTERP_P2 instructions
    /// from their barycentric source VGPRs (the old translator's Info::fs_interpolation).
    [[nodiscard]] bool CollectInterpQualifiers();
    /// A fragment input builtin (FragCoord, FrontFacing, ...), declared once per module.
    Sirit::Id FragmentBuiltin(spv::BuiltIn builtin, Sirit::Id type);
    /// FragCoord scaled back to the native framebuffer (PushData::scene_size), as the old
    /// backend's GetAttribute does.
    Sirit::Id FragCoordComponent(u32 comp);
    Sirit::Id VertexAttributeVar(const VertexInputAttribute& attribute);
    Sirit::Id VertexAttributeComponent(const VertexInputAttribute& attribute, u32 component);
    Sirit::Id VertexBuiltin(spv::BuiltIn builtin);
    Sirit::Id PushData();
    /// BB_V2_TABLE: the per-draw row table (set 2) and the row index the push constant carries.
    /// `TableWord` reads one dword of the row's PushData block; the buffer entries follow it.
    Sirit::Id TableVar();
    /// The flat user-data word of a table module: the row's flat entry (AbiV2::TableFlatEntry)
    /// carries {address, size} of the stage's flattened record, bounds-checked like a V# entry.
    Sirit::Id FlatWord(u32 index);
    Sirit::Id TableRowIndex();
    /// BB_V2_TABLE_DRAW_ID: the row the vertex stage computes (pushed base + gl_DrawID) and the
    /// flat varying that hands it to the fragment stage (builtins are vertex-stage only).
    Sirit::Id TableRowOutput();
    Sirit::Id TableRowInput();
    Sirit::Id TableWord(u32 word);
    Sirit::Id TableLoadU64(u32 word);
    Sirit::Id ViewportPushValue(u32 index);
    Sirit::Id MotionParam();
    /// The old frontend's vertex epilogue: the depth range, the clip-space conversion or the
    /// UI's corner snap, then the mod's injection when one is active.
    [[nodiscard]] bool EmitVertexEpilogue();
    /// Object motion vectors (Shader::MotionVectors): store the final clip position of this
    /// vertex in the motion positions buffer and load the previous frame's one from it, then
    /// write both varyings the fragment stage turns into the motion attachment (the old
    /// backend's EmitVertexMotion).
    [[nodiscard]] bool EmitVertexMotion();
    [[nodiscard]] bool EmitVertexSceneJitter();
    [[nodiscard]] bool EmitFragmentMotion();
    /// The mod's statements in a new block exiting the program: reads gl_Position, runs the
    /// DSL's expressions, writes gl_Position back. The push block is declared here (its layout
    /// is Shader::AbiV2::ModPushData).
    [[nodiscard]] bool EmitInjection();
    /// UiComposition::EdgeParam: a vertex on the game's 16:9 screen edge goes to the output's
    /// edge (emit_spirv_special.cpp, EmitUiEdgeStretch).
    void EmitUiEdgeStretch();
    Sirit::Id InterpInputVar(u32 location, InterpPrimary primary, InterpAux aux);
    Sirit::Id GeometryInputVar(u32 location);
    Sirit::Id GeometryInputComponent(u32 location, Sirit::Id vertex, u32 component);
    Sirit::Id GeometryPosition(Sirit::Id vertex, u32 component);
    Sirit::Id GlInVar();
    Sirit::Id VertexOutput(u32 location);
    /// A vertex output at exactly `location` (`shift` false) or one past it (the emulated clip
    /// distance takes Location 0; the motion varyings keep theirs).
    Sirit::Id VertexOutputAt(u32 location, bool shift);
    Sirit::Id MrtOutput(u32 target);
    Sirit::Id PositionOutput();
    Sirit::Id DepthOutput();
    Sirit::Id PointSizeOutput();
    Sirit::Id LayerOutput();
    Sirit::Id ViewportIndexOutput();
    Sirit::Id DistanceOutput(bool cull);
    void WriteComponent(Sirit::Id var, u32 component, Sirit::Id value);
    void WriteScalar(Sirit::Id var, Sirit::Id value);
    void WriteIntScalar(Sirit::Id var, Sirit::Id value);
    void WriteDistance(Sirit::Id var, u32 index, Sirit::Id value);
    Sirit::Id SwizzledComponent(const std::array<Sirit::Id, 4>& components, u32 mrt, u32 dest);
    Sirit::Id SourcePresent(u32 mrt, u32 source, u32 exp_mask, bool compressed);
    void AddInterface(Sirit::Id var);
    Sirit::Id SubgroupLane();
    bool SplitComputeWave() const { return stage_ == Stage::Compute && subgroup_size_ == 32; }
    Sirit::Id LocalLinearId();
    Sirit::Id WaveScratch();
    Sirit::Id WaveLiveMask();
    Sirit::Id WaveShuffle(Sirit::Id value, Sirit::Id lane);
    Sirit::Id WaveBallot(Sirit::Id predicate);
    void InitWaveSync();
    void WaveRendezvous();
    void CollectWaveMasks();
    std::vector<u8> wave_masks_;
    Sirit::Id live_mask_{};
    Sirit::Id wave_scratch_{};
    Sirit::Id wave_counters_{};
    Sirit::Id wave_phase_{};
    /// Whether bit `lane` of the 64-lane mask is set, as one predicate per IR value and block:
    /// V_CNDMASK chains reuse the same EXEC/VCC mask hundreds of times in a block.
    Sirit::Id LaneBit(u32 mask_value);
    Sirit::Id LaneBitTest(Sirit::Id low, Sirit::Id high);
    /// The wave's 64-lane mask as the two dwords of SPIR-V's 128-bit subgroup ballot
    /// (OpGroupNonUniformBallot), i.e. EXEC/VCC. Shared by the ALU and the tessellation-address
    /// paths: the hull prologue derives the exec pair from a ballot and the address turns it
    /// back into a lane predicate.
    Sirit::Id BallotMask(Sirit::Id predicate);
    Sirit::Id ComputeBuiltin(spv::BuiltIn builtin, u32 component);

    // ---------------------------------------------------------------------------------------
    // State.
    // ---------------------------------------------------------------------------------------
    const Ir::Program& program_;
    const Cfg::Program& cfg_;
    const Cfg::Dominators& dominators_;
    const Cfg::Tree& tree_;
    const Plan::Plan& plan_;
    Stage stage_;
    /// The caller's GCN program identity; non-zero names the module in OpSource.
    u64 program_hash_ = 0;
    const VertexExportMap* exports_ = nullptr;
    u32 subgroup_size_ = 0;
    const ComputeInfo* compute_ = nullptr;
    const FloatModes* float_modes_ = nullptr;
    const GeometryInfo* geometry_ = nullptr;
    const TessellationInfo* tess_ = nullptr;
    const VertexStageInfo* vertex_ = nullptr;
    const FragmentStageInfo* fragment_ = nullptr;
    /// Per plan slot: the stage's image specialization, or null for the default 2-D form.
    std::vector<const ImageSpecialization*> image_specs_;
    /// Per plan slot: the plan Buffer slot is paged on this dispatch (ComputeInfo).
    std::vector<u8> paged_slots_;
    /// BB_LAYER_MEMORY: the BDA page table storage buffer, declared on the first paged access.
    Sirit::Id bda_pagetable_var_ = {};
    const Inject::Program* injection_ = nullptr;
    const BindlessInfo* bindless_ = nullptr;
    /// BB_V2_BINDLESS_ALL: every sampled image kind has a set-1 array (ImageBindlessEligible).
    bool bindless_all_ = false;
    /// BB_V2_JITTER_SHADER: scene vertex shader shifts gl_Position.xy by ndc * w from a BDA slot.
    bool scene_jitter_enabled_ = false;
    /// BB_V2_TABLE: PushData, the V# addresses and their sizes come from the row named by the
    /// push constant; the module declares the set-2 table instead of the buffer descriptors.
    bool table_ = false;
    const ReadyInfo* ready_ = nullptr;
    const Plan::UpscaleHints* upscale_ = nullptr;
    Sirit::Id ready_read_fn_{};
    Sirit::Id ready_read_vec_fn_{};
    Sirit::Id ready_page_base_fn_{};
    Sirit::Id ready_typed_layout_fn_{};
    Sirit::Id ready_typed_element_fn_{};
    Sirit::Id vertex_pull_fn_{};
    /// BB_V2_READY_TYPED_SPEC: the per-format decoder functions (ReadyTypedFormat::Key) and the
    /// pulled-vertex functions built around them.
    std::vector<std::pair<u64, Sirit::Id>> ready_typed_spec_fns_;
    std::vector<std::pair<u64, Sirit::Id>> vertex_pull_spec_fns_;
    std::unordered_map<u32, Sirit::Id> pulled_values_; ///< by VertexStageInfo::pulled index
    Sirit::Id ready_image_table_var_{};
    Sirit::Id ready_sampler_table_var_{};
    Sirit::Id ready_control_var_{};
    Sirit::Id ready_cache_page_var_{};
    Sirit::Id ready_cache_base_var_{};
    /// BB_V2_READY_ONE_WALK: a read's answer while a selection chooses between one and two
    /// aligned dwords (a Function OpVariable must be in the function's first block).
    Sirit::Id ready_read_result_var_{};
    std::array<Sirit::Id, 8> ready_wide_vars_{};
    /// BB_V2_READY_FLAT_ROOTS: the pushed row's BDA, the resolved root BDAs (a root the CPU did
    /// not resolve stays 0), this stage's pushed V# slots (a slot without the filled bit stays
    /// zero) and the scratch words a flat read's selection writes its answer into.
    Sirit::Id ready_flat_bda_var_{};
    /// BB_V2_GPU_FLAT_PREP: the entry function's cached row BDA (computed once in the flat
    /// prologue); helper functions recompute it from the pass constants.
    Sirit::Id ready_row_bda_var_{};
    /// BB_V2_READY_SLIM_6MRT: the zero-page BDA cached once in the flat prologue.
    Sirit::Id ready_zero_bda_var_{};
    std::array<Sirit::Id, 16> ready_aux_ud_vars_{};
    std::array<Sirit::Id, 15> ready_flat_root_vars_{};
    std::array<Sirit::Id, 16> ready_flat_vsharp_vars_{};
    std::array<Sirit::Id, 8> ready_flat_nested_vars_{};
    std::vector<std::pair<u32, u32>> ready_nested_srt_list_;
    std::array<Sirit::Id, 8> ready_flat_word_vars_{};
    /// A wide flat V# read's answer words (S_BUFFER_LOAD_DWORDX2..16, BUFFER_LOAD_DWORDX2..4).
    std::array<Sirit::Id, 16> ready_flat_buf_word_vars_{};
    Sirit::Id ready_flat_word_var_{};
    Sirit::Id ready_lookup_image_fn_{};
    Sirit::Id ready_lookup_sampler_fn_{};
    /// BB_V2_READY_TSHARP_INDEX: pick functions by plan slot (spec key is baked per slot).
    std::unordered_map<u32, Sirit::Id> ready_pick_image_fn_;
    std::unordered_map<u32, Sirit::Id> ready_pick_sampler_fn_;
    /// BB_V2_READY_LAZY_SHARP: state of one scalar-load result (1 deferred, 2 being emitted),
    /// and the leader instruction (block, index) that emits the whole load group.
    std::vector<u8> lazy_sharp_state_;
    std::unordered_map<u32, std::pair<u32, u32>> lazy_sharp_loads_;
    /// Per-word label epoch of the multi-image copy (EmitLazySharpDupValue): a copy emitted in
    /// the current straight-line block dominates the next use and is reused instead of being
    /// emitted once per descriptor word.
    std::vector<u64> lazy_sharp_dup_epoch_;
    /// The main function's scratch word for a lazily picked T#/S# index (declared in entry).
    Sirit::Id ready_picked_index_var_{};
    /// BB_V2_READY_INDEX_PROLOGUE: the control table's epoch comparison and batched uvec4
    /// indices computed once in the entry block; the pickers take them as parameters.
    Sirit::Id ready_index_epoch_ok_var_{};
    Sirit::Id ready_index_image_vec_var_{};
    Sirit::Id ready_index_sampler_vec_var_{};
    /// BB_V2_READY_FLAT_CACHE: straight-line block memo (valid while label_epoch_ matches).
    struct ReadyFlatBdaCacheEntry {
        u32 ordinal = 0;
        u32 d0 = 0;
        u32 d1 = 0;
        Sirit::Id flat{};
        Sirit::Id flat_max{};
        Sirit::Id flat_nonzero{};
    };
    struct ReadyBufSizeCacheEntry {
        u32 d1 = 0;
        u32 records = 0;
        Sirit::Id size{};
    };
    struct ReadyEffSizeCacheEntry {
        u32 size = 0;
        u32 flat_max = 0;
        Sirit::Id eff_size64{};
    };
    u64 ready_flat_cache_epoch_ = ~u64{0};
    std::vector<ReadyFlatBdaCacheEntry> ready_flat_bda_cache_;
    std::vector<ReadyBufSizeCacheEntry> ready_buf_size_cache_;
    std::vector<ReadyEffSizeCacheEntry> ready_eff_size_cache_;
    /// BB_V2_TABLE_DRAW_ID: the row is the pushed base row plus gl_DrawID (vertex) or the flat
    /// varying the vertex stage wrote (fragment).
    bool table_draw_id_ = false;
    Sirit::Id table_var_ = {};
    Sirit::Id table_push_ = {};
    Sirit::Id table_row_ = {};
    Sirit::Id table_row_io_ = {};

    Sirit::Module module_;

    std::unordered_map<u32, Sirit::Id> basic_types_;
    std::unordered_map<u64, Sirit::Id> vector_types_; ///< key: component | count << 32
    std::unordered_map<u64, Sirit::Id> pointer_types_; ///< key: storage | type << 32
    std::unordered_map<u32, Sirit::Id> bda_block_types_; ///< BB_V2_READY_BDA_CONST by member type
    std::map<std::pair<u32, u64>, Sirit::Id> constants_;
    std::unordered_map<u32, Sirit::Id> spec_constants_;
    std::unordered_map<u32, Sirit::Id> undefs_;
    Sirit::Id glsl_ = {};
    Sirit::Id fn_type_ = {};
    Sirit::Id main_fn_ = {};
    Sirit::Id entry_label_ = {};
    Sirit::Id exit_label_ = {};
    Sirit::Id scope_subgroup_ = {};
    Sirit::Id subgroup_lane_var_ = {};
    u32 user_data_binding_ = 65535;
    /// The Shader::AbiV2 stage slot of this module (set from `stage_`): its resource,
    /// constant-table and buffer-offset bindings must not alias another stage's in Set 0.
    u32 binding_slot_ = ::Shader::AbiV2::StageSlotFragment;
    /// The user-data SGPRs the stage reads, packed into Shader::PushData::ud_regs in the same
    /// order the old backend's PushUd does (a vertex stage counts down from the top). A register
    /// outside the mask keeps the flattened record, so the module never reads a slot the binder
    /// did not fill.
    u32 user_data_mask_ = 0;
    bool user_data_vertex_ = false;
    /// Whether the binder can place a buffer below its guest base: when the device's storage
    /// alignment is four bytes the descriptor is exact and the push-data offset would only make
    /// every access chain dynamic.
    bool buffer_offsets_ = true;
    /// The bits of every u32 constant, for AddU32/MulU32 and a constant access-chain index.
    std::unordered_map<u32, u32> const_words_;
    /// Every constant's bits and width, for folding OpBitcast/OpUConvert and integer ALU.
    std::unordered_map<u32, std::pair<u64, u32>> const_bits_;
    /// A bitcast result's source and the block it was emitted in: `bitcast(bitcast(x))` returns
    /// x while x's definition still dominates (same block).
    std::unordered_map<u32, std::pair<Sirit::Id, u64>> bitcast_origin_;
    /// The two u32 words a Make64 was built from (a VCC/EXEC mask usually has this form).
    std::unordered_map<u32, std::pair<Sirit::Id, Sirit::Id>> value64_halves_;
    /// Per-label memo of LaneBit and SubgroupLane; both are pure per invocation, but a value
    /// emitted inside a selection/lane region does not dominate the code after its merge.
    std::unordered_map<u32, std::pair<u64, Sirit::Id>> lane_bits_;
    Sirit::Id lane_load_ = {};
    u64 lane_load_epoch_ = ~u64{0};
    u64 label_epoch_ = 0;
    Sirit::Id user_data_var_ = {};
    bool uses_flat_ud_ = false; ///< UserDataVar or FlatWord was emitted (Error::uses_flat_ud)
    Sirit::Id user_data_struct_ = {};
    std::array<Sirit::Id, ::Shader::AbiV2::BindlessImageKindCount> bindless_images_var_{};
    Sirit::Id bindless_samplers_var_ = {};
    Sirit::Id buffer_struct_ = {};
    Sirit::Id dword_array_ = {};
    Sirit::Id buffer_byte_struct_ = {};
    Sirit::Id buffer_half_struct_ = {};

    std::vector<Sirit::Id> values_;
    std::vector<Sirit::Id> value_types_;
    std::vector<u8> value_ready_;
    std::unordered_map<u32, Sirit::Id> spv_types_; ///< SPIR-V result id -> its type
    std::vector<Sirit::Id> block_labels_; ///< per IR block
    std::vector<Sirit::Id> cfg_labels_;   ///< per CFG block
    std::vector<Sirit::Id> block_exit_labels_; ///< per IR block: its last EXEC guard merge
    u32 current_block_ = Ir::NoBlock; ///< IR block being emitted (the state machine compares it)
    /// BB_V2_LANE_REGIONS: the open lane region's header and merge labels, and after its end the
    /// two predecessors its merges (FlagRegionMerge LaneSelects) take their values from.
    Sirit::Id region_header_{};
    Sirit::Id region_merge_{};
    Sirit::Id region_tail_{};
    /// The label instructions are emitted into now (an EXEC guard's merge, else the block's).
    [[nodiscard]] Sirit::Id CurrentLabel() const;
    bool EmitLaneRegion(const Ir::Inst& inst);
    /// Whether lane regions become branches: split compute must keep wave-exchange barriers
    /// outside divergent lane control; not in the state machine (every block is a case)
    /// and not in hull/domain modules, whose addresses are rebuilt from cached terms at each
    /// access (spirv_tess.cpp), so a term cached in one region would be reused in the next.
    [[nodiscard]] bool LaneRegionsEmitted() const {
        return !SplitComputeWave() && !state_machine_ && stage_ != Stage::Hull && stage_ != Stage::Domain;
    }
    std::vector<u32> ir_of_cfg_;
    std::vector<u32> cfg_of_ir_;

    struct LoopControl {
        u32 header = Cfg::NoBlock;
        u32 merge = Cfg::NoBlock;
        Sirit::Id continue_label = {};
        std::vector<u32> backedges;
        bool emitted = false;
    };
    std::vector<LoopControl> loops_; ///< per CFG header (index = cfg block)
    std::unordered_map<u32, Sirit::Id> continue_labels_;

    struct BlockControl {
        u32 selection_merge = Cfg::NoBlock;
        u32 loop_header = Cfg::NoBlock;
        /// The block is a loop header whose own If declares another selection merge: SPIR-V has
        /// one merge instruction per block, so the header ends with OpLoopMerge + a branch to
        /// this label and the block's instructions and selection live inside the loop.
        Sirit::Id loop_body_label = {};
    };
    std::vector<BlockControl> controls_; ///< per CFG block
    std::vector<u32> merge_owner_;       ///< per CFG block: header whose merge it is
    /// Per CFG header: an empty block that merges there and branches to the shared merge.
    /// SPIR-V lets a block be the merge of exactly one construct, while the GCN CFG routinely
    /// ends several nested constructs at the same join block.
    std::vector<Sirit::Id> split_merges_;
    std::vector<u8> split_emitted_;
    /// Per split header: the value its merge block supplies for each phi of the shared merge.
    std::unordered_map<u32, std::vector<Sirit::Id>> split_values_;

    // State-machine fallback state. `spill_` marks values that need a Function variable:
    // every phi and every value used outside its defining block (the switch removes the
    // original predecessor relation the structured emitter relied on).
    bool state_machine_ = false;
    Sirit::Id sm_state_var_ = {};
    Sirit::Id sm_header_ = {};
    Sirit::Id sm_dispatch_ = {};
    Sirit::Id sm_join_ = {};
    Sirit::Id sm_done_ = {};
    Sirit::Id sm_continue_ = {};
    std::vector<Sirit::Id> sm_phi_vars_;   ///< per IR value (only phi results are set)
    std::vector<Sirit::Id> sm_spill_vars_; ///< per IR value
    std::vector<u8> sm_spill_;             ///< per IR value
    std::vector<u32> sm_state_of_cfg_;     ///< per CFG block; 0 = leave the program

    struct DeferredPhi {
        u32 ir_block = 0;
        u32 phi_index = 0;
        bool in_continue = false;
        u32 header = Cfg::NoBlock;
        std::vector<u32> keys; ///< CFG predecessor, ContinueKey or EntryKey
        std::vector<Sirit::Id> parents;
    };
    std::vector<DeferredPhi> deferred_;
    std::unordered_map<u32, std::vector<Sirit::Id>> continue_values_; ///< header -> per phi
    u32 patch_cursor_ = 0;
    u32 patch_arg_ = 0;

    std::vector<Sirit::Id> buffer_vars_;
    std::vector<Sirit::Id> buffer_byte_vars_;
    std::vector<Sirit::Id> buffer_half_vars_;
    std::unordered_map<u32, Sirit::Id> constant_vars_;
    std::unordered_map<u32, Sirit::Id> fallback_buffers_;
    std::unordered_map<u32, Sirit::Id> fallback_byte_buffers_;
    std::unordered_map<u32, Sirit::Id> fallback_half_buffers_;
    std::unordered_map<u32, Sirit::Id> fallback_images_;
    std::unordered_map<u32, Sirit::Id> fallback_samplers_;
    std::vector<Sirit::Id> image_vars_;
    std::vector<Sirit::Id> sampler_vars_;
    std::vector<u8> image_storage_;
    Sirit::Id lds_var_ = {};
    std::unordered_map<u32, std::vector<u32>> mem_results_;

    std::unordered_map<u32, Sirit::Id> vertex_inputs_;
    std::unordered_map<u32, Sirit::Id> vertex_attribute_vars_; ///< by input location
    std::unordered_map<u32, Sirit::Id> vertex_builtin_vars_;   ///< by spv::BuiltIn
    Sirit::Id push_data_var_ = {};
    std::unordered_map<u32, Sirit::Id> interp_inputs_;
    /// The decorations of every fragment input variable, by Location: one variable per location,
    /// so a second reader with another qualifier is refused rather than mis-decorated.
    std::unordered_map<u32, std::pair<InterpPrimary, InterpAux>> interp_input_qualifiers_;
    /// The interpolation each fragment attribute is read with, resolved from the barycentric VGPR
    /// of its (last) V_INTERP_P2 or from V_INTERP_MOV (the old translator's Info::fs_interpolation).
    struct InterpQualifier {
        InterpPrimary primary = InterpPrimary::Smooth;
        InterpAux aux = InterpAux::None;
    };
    std::array<InterpQualifier, 32> interp_qualifiers_{};
    std::array<u8, 32> interp_qualifier_set_{};
    std::unordered_map<u32, Sirit::Id> fragment_builtin_vars_; ///< by spv::BuiltIn
    std::unordered_map<u32, Sirit::Id> geometry_inputs_; ///< geometry param location
    std::unordered_map<u32, Sirit::Id> tess_patch_vars_; ///< key: attribute | output << 8
    std::unordered_map<u32, Sirit::Id> tess_values_;     ///< folded LDS address expression
    Sirit::Id tess_input_var_ = {};
    Sirit::Id tess_output_var_ = {};
    Sirit::Id tess_coord_var_ = {};
    Sirit::Id tess_primitive_id_var_ = {};
    Sirit::Id tess_invocation_id_var_ = {};
    Sirit::Id tess_level_outer_var_ = {};
    Sirit::Id tess_level_inner_var_ = {};
    /// The plan slot of the descriptor the LDS addresses are built from (the driver's
    /// tessellation constants), or NoSlot. Found on the first TessAddress call.
    u32 tess_constants_slot_ = Plan::NoSlot;
    bool tess_constants_found_ = false;
    Sirit::Id gl_per_vertex_ = {};
    Sirit::Id gl_in_var_ = {};
    std::unordered_map<u32, Sirit::Id> compute_inputs_; ///< key: builtin << 2 | component
    std::unordered_map<u32, Sirit::Id> vertex_outputs_;
    std::unordered_map<u32, Sirit::Id> mrt_outputs_;
    Sirit::Id position_output_ = {};
    Sirit::Id depth_output_ = {};
    Sirit::Id point_size_output_ = {};
    Sirit::Id layer_output_ = {};
    Sirit::Id viewport_index_output_ = {};
    Sirit::Id clip_distance_output_ = {};
    Sirit::Id cull_distance_output_ = {};
    std::vector<Sirit::Id> interfaces_;

    std::string reason_;
    std::string detail_;
    bool failed_ = false;
    bool writes_depth_ = false;
    u64 forward_missing_ = 0;
    u32 missing_id_ = Ir::NoValue;
    std::string missing_what_;
    std::string phase_;
};

} // namespace GcnV2::Spirv
