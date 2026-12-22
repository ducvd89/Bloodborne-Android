// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2, step 5: internals of the SPIR-V builder. The class is deliberately one
// object per program: type, constant and value caches must not leak between modules, and every
// failure carries the machine opcode or the memory kind that was outside the first slice.
#pragma once

#include <map>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <sirit/sirit.h>

#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2::Spirv {

inline constexpr u32 ContinueKey = 0xFFFFFFFEu;
inline constexpr u32 EntryKey = 0xFFFFFFFDu;
/// A deferred phi entry that names a split merge block: the key carries the split header.
inline constexpr u32 SplitKeyBase = 0xFFFF0000u;
/// GCN has eight clip and eight cull distances; the old frontend declares the built-in arrays
/// with this size and zero-initializes them, so unwritten elements cannot cull by garbage.
inline constexpr u32 MaxDistanceOutputs = 8;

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
/// kinds map to these two qualifiers.
enum class InterpPrimary : u8 {
    Smooth,
    NoPerspective,
    Flat,
};
enum class InterpAux : u8 {
    None,
    Centroid,
    Sample,
};

class Builder {
public:
    Builder(const Ir::Program& program, const Cfg::Program& cfg,
            const Cfg::Dominators& dominators, const Cfg::Tree& tree, const Plan::Plan& plan,
            Stage stage, const VertexExportMap* exports, u32 subgroup_size,
            const ComputeInfo* compute, const GeometryInfo* geometry,
            const TessellationInfo* tess, u32 user_data_binding, u32 user_data_mask,
            bool user_data_vertex, bool buffer_offsets, const VertexStageInfo* vertex,
            const FragmentStageInfo* fragment);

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
    /// The push-data slot of a user-data SGPR, when the stage's push block carries it.
    bool UserDataSlot(u32 index, u32& slot) const;
    /// A user-data dword: the push constant when the slot exists, the flattened record otherwise.
    Sirit::Id UserDataWord(u32 index);
    Sirit::Id As(Sirit::Id value, Sirit::Id type);
    Sirit::Id NoteType(Sirit::Id value, Sirit::Id type);
    Sirit::Id SpvTypeOf(Sirit::Id value) const;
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
    [[nodiscard]] bool EmitFormattedBufferStore(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                                const Plan::BufferFormat& format);
    [[nodiscard]] bool EmitGeometryLoad(const Ir::Inst& inst, const Ir::MemInfo& mem);
    [[nodiscard]] bool EmitGeometryStore(const Ir::Inst& inst, const Ir::MemInfo& mem);
    Sirit::Id LoadSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id byte_address,
                           u32 bytes);
    void StoreBufferDword(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id byte_address,
                          Sirit::Id value);
    void StoreSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id byte_address,
                       u32 bytes, Sirit::Id value);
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
    [[nodiscard]] bool EmitImage(const Ir::Inst& inst, const Ir::MemInfo& mem);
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
    Sirit::Id ImageCoordinate(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed,
                              bool integer, u32 base);
    Sirit::Id LodValue(const Ir::Inst& inst, const Ir::MemInfo& mem, bool arrayed);
    Sirit::Id LdsVar();
    Sirit::Id UnpackHalf(Sirit::Id bits, bool high);
    /// One 16-bit component of a compressed EXP pair, unpacked by the color target's export
    /// format (the draw's specialization constant): half, unorm or snorm.
    Sirit::Id UnpackColor16(Sirit::Id bits, bool high, u32 mrt);
    std::vector<u32> MemResults(u32 mem_index);

    // ---------------------------------------------------------------------------------------
    // Interface and resources.
    // ---------------------------------------------------------------------------------------
    Sirit::Id BufferVar(u32 slot);
    Sirit::Id BufferStruct();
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
    Sirit::Id ImageType(const Plan::Resource& resource);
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
    Sirit::Id ViewportPushValue(u32 index);
    Sirit::Id MotionParam();
    /// The old frontend's vertex epilogue: the depth range, the clip-space conversion or the
    /// UI's corner snap.
    void EmitVertexEpilogue();
    /// UiComposition::EdgeParam: a vertex on the game's 16:9 screen edge goes to the output's
    /// edge (emit_spirv_special.cpp, EmitUiEdgeStretch).
    void EmitUiEdgeStretch();
    Sirit::Id InterpInputVar(u32 location, InterpPrimary primary, InterpAux aux);
    Sirit::Id GeometryInputVar(u32 location);
    Sirit::Id GeometryInputComponent(u32 location, Sirit::Id vertex, u32 component);
    Sirit::Id GeometryPosition(Sirit::Id vertex, u32 component);
    Sirit::Id GlInVar();
    Sirit::Id VertexOutput(u32 location);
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
    const VertexExportMap* exports_ = nullptr;
    u32 subgroup_size_ = 0;
    const ComputeInfo* compute_ = nullptr;
    const GeometryInfo* geometry_ = nullptr;
    const TessellationInfo* tess_ = nullptr;
    const VertexStageInfo* vertex_ = nullptr;
    const FragmentStageInfo* fragment_ = nullptr;

    Sirit::Module module_;

    std::unordered_map<u32, Sirit::Id> basic_types_;
    std::unordered_map<u64, Sirit::Id> vector_types_; ///< key: component | count << 32
    std::unordered_map<u64, Sirit::Id> pointer_types_; ///< key: storage | type << 32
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
    Sirit::Id user_data_var_ = {};
    Sirit::Id user_data_struct_ = {};
    Sirit::Id buffer_struct_ = {};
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
    /// The interpolation each fragment attribute is read with, resolved from the barycentric VGPR
    /// of its (last) V_INTERP_P2 (the old translator's Info::fs_interpolation).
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
