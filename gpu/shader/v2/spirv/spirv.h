// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: SPIR-V generation from the SSA IR of step 3, the structured tree
// of step 2 and the resource plan of step 4. The slice covers vertex, fragment and compute
// programs, the export and local programs (Vulkan vertex shaders) in front of a geometry or hull
// shader, and compute with LDS, a workgroup barrier, buffer/LDS atomics and GDS append/consume;
// anything outside the subset is refused with a reason rather than lowered to a module that does
// not mean what the GCN program means. The geometry program is covered through the ES/GS
// rings; the hull and domain programs are lowered from the draw state their callers pass in
// (GeometryInfo, TessellationInfo).
#pragma once

#include <array>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "gcn/regs_geometry.h"
#include "shader/abi_v2/bindings.h"
#include "shader/abi_v2/bindless.h"
#include "shader/abi_v2/ready.h"
#include "shader/frontend/tessellation.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/plan/upscale_hints.h"

namespace Gcn {
struct VsOutputControl;
}

namespace GcnV2::Inject {
struct Program;
}

namespace GcnV2::Spirv {

/// Ready mode configuration: BDA page table resolution plus optional Set 2 -> Set 1 image and
/// sampler hash table lookup (and GPU miss feedback in BB_V2_READY=verify).
struct ReadyInfo {
    u32 page_shift = 0;
    bool allow_images = false;
    bool verify = false;
    /// BB_V2_READY_PAGE_CACHE: the reader keeps the last resolved page base in a function-local
    /// variable and loads the page-table entry as one 64-bit word.
    bool page_cache = false;
    /// BB_V2_READY_ONE_WALK (requires page_cache): a read that stays inside one page resolves
    /// the page once and takes both of its aligned dwords through that base; only a read that
    /// crosses the page boundary translates the next dword again, and a read that fits in its
    /// aligned dword skips the second load altogether.
    bool one_walk = false;
    /// BB_V2_READY_SRT_DIRECT: a run of SRT words is fetched with one 16-byte physical load per
    /// 16-byte chunk (a 16-byte aligned chunk never crosses a page), with the per-dword reader
    /// kept for an unaligned address.
    bool srt_direct = false;
    /// BB_V2_READY_TYPED_FAST: the typed element is read as one 16-byte-aligned chunk (two only
    /// when the element straddles a chunk boundary) behind one readable guard, instead of one
    /// guarded 4-byte read per dword with a second read for the unaligned tail.
    bool typed_fast = false;
    /// BB_V2_READY_TYPED_SPEC: a typed/formatted element whose dfmt/nfmt/DST_SEL the module key
    /// already names (MTBUF instruction, a formatted V# through BufferFormatsState, a pulled
    /// attribute through VertexStageHash) is decoded by a per-format ready_typed_element with the
    /// widths, number conversion and selects folded in.
    bool typed_spec = false;
    /// BB_V2_READY_TYPED_HW: a pulled vertex attribute reads its V# words and the resolved base
    /// prefix from the draw's flat row (ReadyFlatPullAttr) instead of the guest page table.
    bool typed_hw = false;
    /// BB_V2_READY_COST (diagnostic): 0 off, 1 no page-table read, 2 no physical load, 3 no
    /// T#/S# hash lookup. Changes the module, so it is part of the stage state. 1 and 2 replace
    /// the reads' values and therefore disable the wide readers too; 3 does not touch them.
    u32 cost = 0;
    /// BB_V2_READY_TSHARP_INDEX: the module reads its T#/S# bindless index from the push block
    /// and only falls back to the Set 2 hash tables when the pushed entry is ReadyNoIndex.
    bool tsharp_index = false;
    /// BB_V2_READY_FLAT_ROOTS: the recording CPU resolved this draw's root SRTs and its first
    /// dense V# slots into device addresses and pushed the ReadyFlatArgs row's BDA (members
    /// 28..29, so tsharp_index must be on: the row sits after the index block). A root or V#
    /// slot the CPU could not resolve is zero and that read keeps the page-table reader.
    bool flat_roots = false;
    /// BB_V2_READY_UNIFORM_READS: a scalar (S_LOAD/SRT) read's address and data are wave
    /// uniform, so the page walk, the load and its branch are emitted through a subgroup
    /// broadcast. A lane-varying buffer read keeps the per-lane path.
    bool uniform_reads = false;
    /// BB_V2_READY_UNIFORM_INDEX: a Ready T#/S# bindless index built from wave-uniform sharp
    /// operands (GCN descriptors are SGPRs) is not decorated NonUniform; it is broadcast
    /// through the subgroup's first lane instead, so the driver keeps the descriptor access on
    /// its scalar path and does not wrap every sample in a waterfall loop. A sharp operand
    /// that is not statically uniform keeps the old NonUniform decoration.
    bool uniform_index = false;
    /// BB_V2_READY_LAZY_SHARP: with BB_V2_READY_TSHARP_INDEX, the descriptor S_LOADs that feed
    /// one image's T#/S# operands are emitted only in that image's hash-fallback branch. A
    /// draw whose CPU index is present (the normal case) then never reads the descriptors,
    /// while a missing/stale index still runs the old lookup. Off keeps the loads where the
    /// guest program put them.
    bool lazy_sharp = false;
    /// BB_V2_READY_INDEX_PROLOGUE: the pickers read the flat row BDA and the control epoch from
    /// function-local prologue values instead of per-sample loads. Needs flat_roots.
    bool index_prologue = false;
    /// BB_V2_READY_INDEX_ONLY (with BB_V2_READY_TSHARP_INDEX, off in verify): for ordinals
    /// below ReadyIndexPerStage, a missing/stale CPU index returns 0 (bindless null) without
    /// emitting or calling the 8-way hash lookup. Ordinals >= ReadyIndexPerStage keep the lookup.
    bool index_only = false;
    /// BB_V2_READY_FLAT_CACHE (with BB_V2_READY_FLAT_ROOTS): cache ReadyFlatBufferBda and
    /// buffer size per straight-line block (label_epoch_) and hoist the zero-page OpSelect
    /// out of the load_flat chunk loop.
    bool flat_cache = false;
    /// BB_V2_READY_SLIM_6MRT (with BB_V2_READY_FLAT_ROOTS, off in verify): trim residual Ready
    /// branches and SALU in typed flat_only, index_only+index_prologue, zero-page BDA, and bounds.
    bool slim_6mrt = false;
    /// BB_V2_READY_LANE_OPS: the module may also carry DS_SWIZZLE_B32 (a lane permutation
    /// through subgroup shuffles) and the cache operations (a no-op in the v2 emitter). Neither
    /// touches guest memory, so the read-only admission still covers every guest read. LDS stays
    /// refused: Vulkan forbids Workgroup storage in vertex/fragment stages, so admitting it here
    /// would only move the refusal to the lowering check.
    bool lane_ops = false;
    /// BB_V2_READY_MIP_BIAS: this stage runs in a G-buffer pass while the temporal upscaler's
    /// scene LOD bias is active, so eligible samplers carry bit 8 (apply_scene_mip_bias).
    bool scene_mip_bias = false;
    /// BB_V2_SMART_MIP_BIAS (default true): only fragment samplers with interpolated surface UVs
    /// receive `scene_mip_bias`.
    bool smart_mip_bias = true;
    /// BB_V2_READY_MOTION: allow `VertexStageInfo::motion_vectors` on Ready vertex modules.
    bool allow_motion = false;
    /// BB_V2_READY_GEOM_TESS: allow Local, Export, Hull, Domain and Geometry stages, reading
    /// Hull/Domain/Geometry user data, roots, V#s and T#/S# indices from flat_bda + 512.
    bool multistage = false;
    /// BB_V2_GPU_FLAT_PREP: the push block is 52 bytes (48 pass constants + the draw's row id);
    /// user data, T#/S# indices and the flat row's BDA come from a device-local ReadyGpuDrawRow
    /// at rows_base + draw_id * row stride, prepared by the ready_flat_prep compute shader.
    bool gpu_flat_prep = false;
    /// BB_GAME_VK_DIRECT_MOTION_DYNAMIC: with gpu_flat_prep, EmitVertexMotion reads motion_param
    /// from ReadyGpuDrawRow (filled on the GPU thread before prep dispatch) instead of
    /// ReadyCompactPassPush.
    bool motion_param_from_row = false;
    /// BB_V2_READY_FORMATTED: a read-only V# may be a BUFFER_LOAD_FORMAT_* target. Its dfmt,
    /// nfmt and DST_SEL are decoded from the draw's V# words 3 at run time, so the emitted
    /// values follow the descriptor even when it changes after selection. The selection key
    /// (ModuleStageState) still hashes BufferFormatsState/TableFormatsState for compatibility
    /// with the non-Ready path and its admission, so a different V# format still selects a
    /// different module. Writes, stores, atomics and TFE stay refusals.
    bool allow_formatted = false;
    /// BB_V2_READY_UNIFORM_FLAT: the flat row's root BDAs and V# slots are broadcast through
    /// the subgroup's first lane once in the prologue. The per-read guard is then a
    /// wave-uniform branch instead of one divergent branch per fragment, and the driver can
    /// keep the flat address arithmetic on its scalar path. The page-table reader's base is
    /// not broadcast: a cache miss may be lane-varying. Off emits exactly the old module.
    bool uniform_flat = false;
    /// BB_V2_READY_FLAT_ONLY (with BB_V2_READY_FLAT_ROOTS): a flat root or V# read is emitted
    /// as the direct load only, with no page-table fallback arm. A zero (unresolved) row entry
    /// reads the pushed zero page, so the module is safe but wrong for a draw whose row is not
    /// complete; the switch exists for the G-buffer measurement, not as a default.
    bool flat_only = false;
    /// BB_V2_READY_BDA_CONST: every read-only PhysicalStorageBuffer load goes through a
    /// one-member Block whose member is NonWritable, so the driver may treat the load as a
    /// constant read (its scalar path when the address is wave uniform) instead of a possibly
    /// written global load. The loaded bytes and the addresses are unchanged.
    bool bda_const = false;
    /// BB_V2_READY_TYPED_LAZY_WINDOW: a typed element's 8-dword window is decoded only in the
    /// page-table arm, so a flat hit skips it. Off keeps the window decoded on both arms.
    bool typed_lazy_window = false;
    /// BB_V2_READY_NESTED_SRT: resolve 2nd-level nested SRTs (ud -> SRT1 -> SRT2 -> V#/CB) and
    /// extra flat V# slots (8..15) from the extended flat row.
    bool nested_srt = false;
    /// True while the module's reads return real guest data (cost 0 or the hash-only 3).
    [[nodiscard]] bool ReadsRealData() const { return cost == 0 || cost == 3; }
};

/// BB_V2_READY_TYPED: the shared runtime typed-buffer decoder (spirv_ready_typed.cpp) lowers
/// every format the translation-time formatted-load path lowers except Ubnorm; SnormNz is
/// decoded for the formatted path's 8/16-bit components, while the typed admission keeps
/// refusing it (ReadyTypedFormatDecodable). The values match the old path; the only differences
/// are the 2_10_10_10 SNORM saturation at -1 (UnpackSnorm's rule, which the vertex pull also
/// uses) and an unobservable ufloat NaN payload.
[[nodiscard]] bool ReadyTypedFormatDecodable(const Plan::BufferFormat& format);

enum class Stage : u8 {
    Vertex,
    Fragment,
    Compute,
    /// GCN export shader (the vertex-class program in front of a geometry shader). It is a
    /// Vulkan vertex program writing the attributes the geometry shader reads; its ES-ring
    /// stores (MUBUF with GLC and SLC) become those outputs instead of guest-memory writes.
    Export,
    /// GCN local shader (the vertex-class program in front of the hull shader). It is a Vulkan
    /// vertex program; its LDS stores address the patch the driver runs it on, whose base is
    /// zero, so the patch-relative offset is the attribute and the store becomes an output.
    Local,
    /// GCN geometry shader. A Vulkan geometry program: its ES-ring reads (MUBUF loads with
    /// both coherence bits) become the arrayed inputs at the locations the export stage
    /// writes, S_SENDMSG's emit/cut become OpEmitVertex/OpEndPrimitive, and its GS-VS ring
    /// stores become the outputs at the map the copy shader defines (`GeometryInfo`).
    Geometry,
    /// GCN hull shader (Vulkan tessellation control). The patch passes through LDS: input
    /// control points are the arrayed input patch, LDS stores become the invocation's output
    /// control point or a per-patch attribute, tessellation-factor stores become the
    /// gl_TessLevel* patch outputs, and the packed patch/invocation V1 field becomes
    /// gl_InvocationID (zero in a passthrough shader). S_BARRIER is the TCS barrier.
    Hull,
    /// GCN domain shader (Vulkan tessellation evaluation): its V0/V1 are gl_TessCoord, V2 the
    /// per-group patch id (0), V3 gl_PrimitiveID, and its LDS reads the hull shader's patch.
    Domain,
};

/// Stage::Export and Stage::Local are the GCN programs in front of a geometry or hull shader;
/// Vulkan runs them as vertex shaders. They take the vertex-class lowering (VGPR entry values
/// are attributes, EXP writes gl_Position and parameters) plus the ring lowering each one adds:
/// the export shader's ES-ring stores become the outputs the geometry shader reads, and the
/// local shader's patch-relative LDS stores become the attributes the hull shader reads.
[[nodiscard]] constexpr bool IsVertexClass(Stage stage) noexcept {
    return stage == Stage::Vertex || stage == Stage::Export || stage == Stage::Local;
}

/// The stages that end a vertex-class program and write gl_Position plus the parameter
/// locations with EXP: the vertex-class ones and the domain stage (the old backend's
/// TessellationEval output block is the same `DefineVertexBlock`).
[[nodiscard]] constexpr bool IsVertexOutput(Stage stage) noexcept {
    return IsVertexClass(stage) || stage == Stage::Domain;
}

/// The Shader::AbiV2 stage slot of a module: the layout order StageSlot* in
/// shader/abi_v2/bindings.h. Every stage of a multi-stage pipeline gets its own resource,
/// constant-table and buffer-offset ranges; the plain VS+PS pair keeps the numbers it had.
[[nodiscard]] constexpr u32 BindingSlot(Stage stage) noexcept {
    switch (stage) {
    case Stage::Hull:
        return ::Shader::AbiV2::StageSlotTessellationControl;
    case Stage::Domain:
        return ::Shader::AbiV2::StageSlotTessellationEval;
    case Stage::Geometry:
        return ::Shader::AbiV2::StageSlotGeometry;
    case Stage::Vertex:
    case Stage::Export:
    case Stage::Local:
        return ::Shader::AbiV2::StageSlotVertex;
    case Stage::Compute:
        return ::Shader::AbiV2::StageSlotCompute;
    default:
        return ::Shader::AbiV2::StageSlotFragment;
    }
}

/// The FP execution modes an old-backend module declares (SPV_KHR_float_controls): the mode
/// registers of the stage and the device's support decide them, and the driver runs the shader
/// with the modes from there. A module without them runs in whatever FP mode the previous shader
/// left, so they are module content and belong to the module key.
struct FloatModes {
    bool denorm_flush32 = false;    ///< FP_DENORM_MODE32 == InOutFlush
    bool denorm_flush16 = false;    ///< FP_DENORM_MODE16_64 == InOutFlush (device supports fp16)
    bool denorm_flush64 = false;    ///< the same for fp64
    bool denorm_preserve16 = false; ///< FP_DENORM_MODE16_64 == InOutAllow
    bool denorm_preserve64 = false;
    bool round_to_zero32 = false; ///< FP_ROUND_MODE32 == ToZero
    bool round_to_zero16 = false;
    bool round_to_zero64 = false;
    bool signed_zero_inf_nan16 = false; ///< the device preserves them and the program uses fp16
    bool signed_zero_inf_nan32 = false;
    bool signed_zero_inf_nan64 = false;
};

struct ImageSpecialization;
struct SamplerSpecialization;

/// The COMPUTE_* register state a dispatch runs a compute program with. The SPIR-V module
/// depends on it: LocalSize comes from COMPUTE_NUM_THREAD_X/Y/Z, the TGID SGPRs after the user
/// data from COMPUTE_PGM_RSRC2.TGID_*_ENA and the LDS window from COMPUTE_PGM_RSRC2.LDS_SIZE.
/// A cache key for the module must therefore include every field, exactly as the graphics key
/// includes the stage registers of RuntimeInfo.
struct ComputeInfo {
    std::array<u32, 3> num_thread{1, 1, 1}; ///< COMPUTE_NUM_THREAD_X/Y/Z
    std::array<bool, 3> tgid_enable{};      ///< COMPUTE_PGM_RSRC2.TGID_{X,Y,Z}_ENA
    u32 user_data_dwords = 0;               ///< COMPUTE_PGM_RSRC2.NUM_USER_REGS: s0..sN-1
    u32 lds_size = 0;                       ///< COMPUTE_PGM_RSRC2.LDS_SIZE in bytes
    FloatModes float_modes;                 ///< COMPUTE_PGM_RSRC1/2's FP modes
    /// The plan's Image slots whose T# is not the default 2-D float form (an integer texel
    /// type, a storage image's concrete format). See FragmentStageInfo::images.
    std::vector<ImageSpecialization> images;
    /// The plan's Sampler slots whose S# needs the two bits the old frontend folds in.
    std::vector<SamplerSpecialization> samplers;
    /// BB_LAYER_MEMORY: bit `i` is the `i`-th plan Buffer (in plan order) whose V# spans paged
    /// guest memory: the module reads the slot's record and follows the BDA page table.
    u64 paged_buffer_mask = 0;
    /// The page size shift of that table (the profile's sparse_page_shift).
    u32 sparse_page_shift = 0;
    /// The descriptor binding of the page table (Shader::AbiV2::BdaPageTableBinding).
    u32 bda_pagetable_binding = 0;
    /// The dispatch runs the game's buffer copy shader: its stores also write the guest mirror
    /// half of the page table (so the CPU sees what the GPU wrote).
    bool is_buffer_copy_shader = false;
};

/// The primitive topology a geometry program's input array holds (Vulkan's input modes).
enum class GeometryInputPrimitive : u8 {
    Points,
    Lines,
    LinesAdjacency,
    Triangles,
    TrianglesAdjacency,
};

enum class GeometryOutputPrimitive : u8 {
    Points,
    LineStrip,
    TriangleStrip,
};

/// One component of the geometry program's GS-VS ring store: the copy shader (the hardware
/// vertex program that runs after the geometry shader) exports ring byte offset
/// `ring_offset` of the first output vertex to `location`/`component`, or to gl_Position.
/// The map is draw state (the copy shader's program), not program state, so the translator
/// cannot derive it from the geometry program; a caller has to pass it.
struct GeometryOutput {
    u32 ring_offset = 0; ///< copy-shader read offset in bytes (the attr_map key)
    u16 location = 0;    ///< parameter output location (unused for the position)
    u8 component = 0;    ///< 0..3
    bool position = false;

    [[nodiscard]] bool operator==(const GeometryOutput&) const noexcept = default;
};

/// The geometry shader's draw state: the topology and output count are Vulkan execution modes
/// (module content), and the GS-VS ring layout is the copy shader map. Without it the program
/// is refused (`geometry_state`) instead of guessing where its outputs land.
struct GeometryInfo {
    GeometryInputPrimitive in_primitive = GeometryInputPrimitive::Triangles;
    GeometryOutputPrimitive out_primitive = GeometryOutputPrimitive::TriangleStrip;
    u8 input_vertices = 3;      ///< vertices per input primitive (size of the input arrays)
    u32 output_vertices = 3;    ///< VGT_GS_MAX_VERT_OUT: ExecutionMode OutputVertices
    u32 ring_vertices = 3;      ///< the copy shader's output_vertices (ring component stride)
    u32 dwords_per_vertex = 16; ///< VGT_GS_VERT_ITEMSIZE: the ring output size
    u32 invocations = 1;        ///< VGT_GS_INSTANCE_CNT
    std::span<const GeometryOutput> outputs; ///< ring offset -> output component
};

/// The tessellation pipeline's draw state: the driver's tessellation-constants buffer (the same
/// nine dwords the old frontend reads from guest memory, frontend/tessellation.h), the domain
/// topology and the control-point counts. The strides decide how an LDS address decomposes into
/// a control point, an attribute and a component; the topology and the two counts are Vulkan
/// execution modes (module content), so all of it belongs to the module key.
///
/// LDS layout the driver uses (from the old frontend's hull transform):
///   input control points of every patch | output control points | per-patch attributes
/// The output region starts at `hs_output_base` (0 when the hull shader is a passthrough and the
/// output overlaps the input), and the per-patch region at `patch_const_base`
/// (= hs_output_base + patch_output_size for one patch in the group). Every patch is `ls_stride`
/// bytes per input control point and `hs_cp_stride` per output one; a 16-byte attribute is one
/// location.
///
/// The translator cannot read this buffer itself: it is guest memory the driver fills per draw,
/// and the old runtime reads it through the user-data V# while translating. A caller that
/// builds a Hull/Domain module must therefore pass the same values it will bind; without them
/// the program is refused (`tess_state`) rather than built with guessed strides.
struct TessellationInfo {
    Shader::TessellationDataConstantBuffer constants{};
    ::Gcn::TessellationType primitive = ::Gcn::TessellationType::Triangle;
    ::Gcn::TessellationPartitioning partitioning = ::Gcn::TessellationPartitioning::Integer;
    ::Gcn::TessellationTopology topology = ::Gcn::TessellationTopology::TriangleCcw;
    u32 input_control_points = 3;  ///< patch size (LS output / gl_in array)
    u32 output_control_points = 3; ///< TCS OutputVertices; 1 means a passthrough hull shader
    /// Physical SGPR index the draw leaves VGT_TF_MEMORY_BASE in, i.e. the register whose entry
    /// value a hull shader's factor-buffer stores use as their scalar offset. The old frontend
    /// marks that register Attribute::TessFactorsBufferBase in the prologue
    /// (frontend/translate/translate.cpp) and lowers every store that reads it to a
    /// gl_TessLevel* output; v2 has no attributes, so the caller names the register instead and
    /// the translator matches the store's SOFFSET value against it. The caller derives the index
    /// from SPI_SHADER_PGM_RSRC2.USER_SGPR and the user-data slot of VGT_TF_MEMORY_BASE; it is
    /// program state, not a guessed constant, because the same shader may be dispatched with
    /// different user-data layouts (the corpus has stores at s8 and s16). Ir::NoValue means
    /// "not a factor buffer": a hull buffer store is then a guest-memory write.
    u32 factor_buffer_sgpr = Ir::NoValue;
};

/// One bit of the decoded MIMG modifier set. The enum values are bit indices; using them as
/// masks directly (as the step-5 gate did) tests the wrong bits.
[[nodiscard]] constexpr u32 MimgBit(GcnV2::MimgModifier modifier) noexcept {
    return 1u << u32(modifier);
}

/// The view dimension of one plan image as the draw's T# names it. Cubes are a 2-D array view
/// (VkImageViewType::e2DArray): `cube` only says that the sample coordinates need the GCN
/// (ma, sc, tc) -> (x, y, face) conversion.
enum class ImageDim : u8 {
    Dim1D,
    Dim2D,
    Dim3D,
};

/// The sampled type of one plan image: the T# number format's class. Integer texels are read as
/// their bits into the float VGPRs (the old backend's `is_integer` bitcast).
enum class ImageSampleClass : u8 {
    Float,
    UInt,
    SInt,
};

/// One plan Image slot's runtime specialization. The default (no entry) is a non-arrayed 2-D
/// float sampled image, the only form the ABI declared before this field existed. Every entry
/// is module content and belongs to the stage hash.
/// A storage image's declared format. SPIR-V requires a concrete format for image atomics (the
/// texel pointer has no format to take from the bound view), and Vulkan's
/// shaderStorageImageReadWithoutFormat is not requested by the device, so a read storage image
/// carries the T#'s 32-bit format class instead of the format-less default.
enum class ImageFormatClass : u8 {
    Unknown, ///< format-less (write-only storage, the old default)
    R32Uint,
    R32Sint,
    R32Float,
};

struct ImageSpecialization {
    u32 slot = 0;                          ///< Plan::Resource::slot
    ImageDim dim = ImageDim::Dim2D;
    bool arrayed = false;                  ///< the VkImageViewType has an array layer
    bool cube = false;                     ///< GCN cube T#: sample coordinates need the face fix
    ImageSampleClass sample = ImageSampleClass::Float;
    ImageFormatClass format = ImageFormatClass::Unknown;
    /// The T# is an sRGB number format and some sampler of the stage forces a software degamma:
    /// the host view decodes sRGB already, so that use must not decode twice (the old
    /// frontend's `img.GetNumberFmt() != Srgb` test, resource_patching_pass.cpp).
    bool is_srgb = false;
    /// The T#'s number conversion (the old frontend's ApplyReadNumberConversionVec4). The host
    /// view already returns the remapped format's raw texel (a Uint/SInt view for uscaled,
    /// sscaled and snorm-nyz), so the module applies the conversion after the fetch.
    Gcn::NumberConversion num_conversion = Gcn::NumberConversion::None;
    /// A storage image's T# destination selects, packed by PackStorageSwizzle (0: identity). A
    /// storage view cannot swizzle in Vulkan, so the module applies them itself: reads through
    /// the selects, writes through their inverse (the old frontend's ApplySwizzle on is_storage).
    u16 storage_swizzle = 0;

    bool operator==(const ImageSpecialization&) const noexcept = default;
};

/// The four CompSwizzle values of a T#'s destination selects, 3 bits each (r in the low bits);
/// zero for the identity mapping, so a stage without a swizzled storage image keeps its key.
[[nodiscard]] inline u16 PackStorageSwizzle(const Gcn::CompMapping& mapping) noexcept {
    u16 packed = 0;
    bool identity = true;
    for (u32 i = 0; i < 4; ++i) {
        const u32 select = u32(mapping.array[i]);
        identity = identity && select == u32(Gcn::CompSwizzle::Red) + i;
        packed |= u16((select & 7u) << (3 * i));
    }
    return identity ? 0 : packed;
}

[[nodiscard]] inline Gcn::CompMapping UnpackStorageSwizzle(u16 packed) noexcept {
    Gcn::CompMapping mapping{};
    for (u32 i = 0; i < 4; ++i) {
        mapping.array[i] = Gcn::CompSwizzle((packed >> (3 * i)) & 7u);
    }
    return mapping;
}

/// One plan Sampler slot's runtime specialization. The default (no entry) is the plain S# the
/// binder binds: the old frontend reads two S# bits at translation time and changes the sample,
/// so a stage with either bit is module content. Only flagged slots have an entry, so a stage
/// without one keeps its old module hash.
struct SamplerSpecialization {
    u32 slot = 0;                      ///< Plan::Resource::slot
    /// S# FORCE_UNNORMALIZED: the VADDR holds texels, so the module divides each spatial
    /// coordinate by the level-0 extent (the old frontend's sample_coord).
    bool force_unnormalized = false;
    /// S# FORCE_DEGAMMA: the module decodes the fetched RGB from sRGB to linear in software
    /// unless the T# itself is sRGB (the old frontend's ApplyForceDegamma).
    bool force_degamma = false;

    bool operator==(const SamplerSpecialization&) const noexcept = default;
};

/// Coordinate components a sampled image of `spec` takes (null: the module's default 2-D).
[[nodiscard]] constexpr u32 ImageCoordinateCount(const ImageSpecialization* spec) noexcept {
    if (spec == nullptr) {
        return 2;
    }
    switch (spec->dim) {
    case ImageDim::Dim1D:
        return spec->arrayed ? 2u : 1u;
    case ImageDim::Dim2D:
        return spec->arrayed ? 3u : 2u;
    case ImageDim::Dim3D:
        return 3u;
    }
    return 2;
}

/// Components of a Grad or offset operand: the coordinate count without the array index.
[[nodiscard]] constexpr u32 ImageSpatialDimensions(const ImageSpecialization* spec) noexcept {
    if (spec == nullptr) {
        return 2;
    }
    switch (spec->dim) {
    case ImageDim::Dim1D:
        return 1;
    case ImageDim::Dim2D:
        return 2;
    case ImageDim::Dim3D:
        return 3;
    }
    return 2;
}

/// VGPRs before the coordinates in an IMAGE_SAMPLE VADDR, per the GCN ISA "VGPR usage":
/// [offsets] [bias] [compare] [derivatives] coordinates [lod | clamp]. The derivative block is
/// four dwords (dx.xy, dy.xy) for 1-D/2-D views and six (dx.xyz, dy.xyz) for a 3-D view; a
/// coarse derivative (_CD) takes the same block. The lod/clamp word follows the coordinates and
/// is not part of this count.
[[nodiscard]] constexpr u32 ImageModifierWords(u32 mods,
                                               const ImageSpecialization* spec) noexcept {
    u32 words = 0;
    words += (mods & MimgBit(GcnV2::MimgModifier::Offset)) != 0 ? 1u : 0u;
    words += (mods & MimgBit(GcnV2::MimgModifier::LodBias)) != 0 ? 1u : 0u;
    words += (mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0 ? 1u : 0u;
    if ((mods & (MimgBit(GcnV2::MimgModifier::Derivative) |
                 MimgBit(GcnV2::MimgModifier::CoarseDerivative))) != 0) {
        words += 2u * ImageSpatialDimensions(spec);
    }
    return words;
}

/// The 2-D default of the pre-specialization ABI: image slots without an ImageSpecialization
/// keep this form.
[[nodiscard]] constexpr u32 ImageModifierWords(u32 mods) noexcept {
    return ImageModifierWords(mods, nullptr);
}

/// A storage image (Sampled=2): written, or atomically updated (which never uses the sampled
/// path). A read-write image keeps this and reads through OpImageRead.
[[nodiscard]] inline bool IsStorageImageUsage(const Plan::Resource& resource) noexcept {
    return (resource.usage & (Plan::UsageStore | Plan::UsageAtomic)) != 0;
}

/// The set-1 array one plan image belongs to, or Count when it cannot live in one. The class is
/// the SPIR-V image type the module declares: dimension, arrayed, depth compare and sampled
/// type. A cube is a 2-D array view (the coordinate fix is code, not a type bit); a 3-D image
/// is never arrayed. Storage images keep their set-0 descriptor: their declared format and the
/// general layout differ from a sampled array.
[[nodiscard]] constexpr ::Shader::AbiV2::BindlessImageKind BindlessImageKindOf(
    const Plan::Resource& resource, const ImageSpecialization* spec) noexcept {
    if (IsStorageImageUsage(resource) ||
        (resource.usage & (Plan::UsageSample | Plan::UsageGather | Plan::UsageLoad)) == 0) {
        return ::Shader::AbiV2::BindlessImageKind::Count;
    }
    const ImageDim dim = spec != nullptr ? spec->dim : ImageDim::Dim2D;
    const bool arrayed = spec != nullptr ? spec->arrayed
                                         : (resource.usage & Plan::UsageArray) != 0;
    const ImageSampleClass sample =
        spec != nullptr ? spec->sample : ImageSampleClass::Float;
    if (dim == ImageDim::Dim3D && arrayed) {
        return ::Shader::AbiV2::BindlessImageKind::Count;
    }
    // A compare (PCF) sample needs a depth image; Vulkan's depth forms are 1-D/2-D, and a cube
    // is the 2-D array one. The generator refuses a compare on an integer image, so the float
    // test here only mirrors ImageType.
    const bool depth = dim == ImageDim::Dim2D && sample == ImageSampleClass::Float &&
                       (resource.usage & Plan::UsageCompare) != 0;
    using Kind = ::Shader::AbiV2::BindlessImageKind;
    if (depth) {
        return arrayed ? Kind::Depth2DArray : Kind::Depth2D;
    }
    switch (dim) {
    case ImageDim::Dim1D:
        switch (sample) {
        case ImageSampleClass::UInt:
            return arrayed ? Kind::UInt1DArray : Kind::UInt1D;
        case ImageSampleClass::SInt:
            return arrayed ? Kind::SInt1DArray : Kind::SInt1D;
        case ImageSampleClass::Float:
            break;
        }
        return arrayed ? Kind::Float1DArray : Kind::Float1D;
    case ImageDim::Dim3D:
        switch (sample) {
        case ImageSampleClass::UInt:
            return Kind::UInt3D;
        case ImageSampleClass::SInt:
            return Kind::SInt3D;
        case ImageSampleClass::Float:
            break;
        }
        return Kind::Float3D;
    case ImageDim::Dim2D:
        break;
    }
    switch (sample) {
    case ImageSampleClass::UInt:
        return arrayed ? Kind::UInt2DArray : Kind::UInt2D;
    case ImageSampleClass::SInt:
        return arrayed ? Kind::SInt2DArray : Kind::SInt2D;
    case ImageSampleClass::Float:
        break;
    }
    return arrayed ? Kind::Array2D : Kind::Plain2D;
}

/// Whether one plan image lives in a set-1 array. `all` is BB_V2_BINDLESS_ALL: when off, only
/// the step-1 forms (plain 2-D float, its arrayed variant and the depth forms) are accepted and
/// a 1-D/3-D/cube/integer image keeps its set-0 descriptor while the stage's other images stay
/// bindless. A number conversion does not change this: the sampled type is the remapped
/// format's class. There is no default for `all`: the module's declared arrays and the binder's
/// choice must follow one flag.
[[nodiscard]] inline bool ImageBindlessEligible(
    const Plan::Resource& resource, const ImageSpecialization* spec, bool all) noexcept {
    if (BindlessImageKindOf(resource, spec) == ::Shader::AbiV2::BindlessImageKind::Count) {
        return false;
    }
    if (all || spec == nullptr) {
        return true;
    }
    return spec->dim == ImageDim::Dim2D && !spec->cube &&
           spec->sample == ImageSampleClass::Float;
}

[[nodiscard]] inline const ImageSpecialization* FindImageSpecialization(
    const std::vector<ImageSpecialization>* specs, u32 slot) noexcept {
    if (specs == nullptr) {
        return nullptr;
    }
    for (const auto& spec : *specs) {
        if (spec.slot == slot) {
            return &spec;
        }
    }
    return nullptr;
}

[[nodiscard]] inline const SamplerSpecialization* FindSamplerSpecialization(
    const std::vector<SamplerSpecialization>* specs, u32 slot) noexcept {
    if (specs == nullptr) {
        return nullptr;
    }
    for (const auto& spec : *specs) {
        if (spec.slot == slot) {
            return &spec;
        }
    }
    return nullptr;
}

[[nodiscard]] constexpr u32 ReadyImageSpecKey(const Plan::Resource& resource,
                                              const ImageSpecialization* spec) noexcept {
    const auto kind = BindlessImageKindOf(resource, spec);
    const ImageDim dim = spec != nullptr ? spec->dim : ImageDim::Dim2D;
    const bool arrayed =
        spec != nullptr ? spec->arrayed : (resource.usage & Plan::UsageArray) != 0;
    const bool cube = spec != nullptr ? spec->cube : false;
    const ImageSampleClass sample = spec != nullptr ? spec->sample : ImageSampleClass::Float;
    const auto num_conversion =
        spec != nullptr ? spec->num_conversion : Gcn::NumberConversion::None;
    const bool is_srgb = spec != nullptr ? spec->is_srgb : false;
    return ::Shader::AbiV2::ReadySpecKeyImage(kind, u32(dim), arrayed, cube, u32(sample),
                                              u32(num_conversion), is_srgb);
}

[[nodiscard]] constexpr bool ResourceAppliesSceneMipBias(
    const Plan::Resource& resource, bool stage_scene_mip_bias, bool fragment_class,
    const Plan::UpscaleHints* upscale, bool smart_mip_bias) noexcept {
    if (!stage_scene_mip_bias ||
        (resource.usage & (Plan::UsageCompare | Plan::UsageGatherLevelZero)) != 0) {
        return false;
    }
    if (!fragment_class || !smart_mip_bias) {
        return true;
    }
    return upscale == nullptr || upscale->SurfaceSampler(resource.slot);
}

[[nodiscard]] constexpr u32 ReadySamplerSpecKey(const Plan::Resource& resource,
                                              const SamplerSpecialization* spec,
                                              bool apply_scene_mip_bias = false) noexcept {
    const bool force_unnormalized = spec != nullptr ? spec->force_unnormalized : false;
    const bool force_degamma = spec != nullptr ? spec->force_degamma : false;
    const bool gather_lz = (resource.usage & Plan::UsageGatherLevelZero) != 0;
    const bool compare = (resource.usage & Plan::UsageCompare) != 0;
    return ::Shader::AbiV2::ReadySpecKeySampler(force_unnormalized, force_degamma, gather_lz,
                                                compare, resource.sampler_edits,
                                                apply_scene_mip_bias);
}

[[nodiscard]] const char* StageName(Stage stage) noexcept;

struct Error {
    std::string reason; ///< short category used by the corpus report
    std::string detail; ///< the opcode, pc or other context
    /// Output of a successful Generate: the module reads a user-data word outside its packed
    /// SGPR slots (the set-0 user-data buffer, or a table module's flat entry). A module that
    /// never does needs no flat record at draw time.
    bool uses_flat_ud = false;
};

/// A system output a POS1..POS3 component can carry. The map is draw state (PA_CL_VS_OUT_CNTL),
/// not program state, so the translator cannot derive it from the shader; GCN-only flags (edge,
/// kill, cut) have no Vulkan output and are not represented.
enum class ExportOutput : u8 {
    None,
    PointSize,
    Layer,         ///< RenderTargetIndex -> gl_Layer
    ViewportIndex, ///< -> gl_ViewportIndex
    ClipDistance,  ///< -> gl_ClipDistance[index]
    CullDistance,  ///< -> gl_CullDistance[index]
};

struct ExportSlot {
    ExportOutput output = ExportOutput::None;
    u8 index = 0; ///< distance index 0..7 (ClipDistance/CullDistance)

    [[nodiscard]] bool operator==(const ExportSlot&) const noexcept = default;
};

/// The four components of each of POS1..POS3 (EXP targets 13..15), as the draw maps them.
struct VertexExportMap {
    std::array<std::array<ExportSlot, 4>, 3> position{};

    [[nodiscard]] bool operator==(const VertexExportMap&) const noexcept = default;
};

/// The map of a typical Bloodborne draw: POS1.x is the point size (vs_out_misc_enable and
/// use_vtx_point_size), the other components and POS2/POS3 carry nothing. The 1057 corpus
/// refusals export only target 13 with en=0x3.
[[nodiscard]] VertexExportMap DefaultVertexExportMap() noexcept;

/// Mirrors MapOutputs (render/pipeline_key.cpp): the enabled outputs compacted into POS1..POS3.
[[nodiscard]] VertexExportMap
VertexExportMapFromControl(const Gcn::VsOutputControl& control) noexcept;

/// The values a V_INTERP_P2 produces for an SPI_PS_INPUT_CNTL slot the vertex shader does not
/// write (the old translator's DefaultValues, vector_interpolation.cpp).
inline constexpr std::array<std::array<float, 4>, 4> FragmentDefaultInputValues = {
    std::array{0.0f, 0.0f, 0.0f, 0.0f},
    std::array{0.0f, 0.0f, 0.0f, 1.0f},
    std::array{1.0f, 1.0f, 1.0f, 0.0f},
    std::array{1.0f, 1.0f, 1.0f, 1.0f},
};

/// The clip distances an NVIDIA host receives as a varying instead of the built-in (the old
/// backend's runtime_info.h MaxEmulatedClipDistances: 4 of the 8 slots, the varying takes one
/// location). Exported distances or user planes beyond the fourth are refused, not written out
/// of the array.
inline constexpr u32 EmulatedClipDistanceCount = 4;

/// How the fragment module gets its interpolants. The old backend's `fs_interpolation` only has
/// qualifiers; the extension that provides them decides the interface:
/// `Amd` is SPV_AMD_shader_explicit_vertex_parameter (the I/J builtins and ExplicitInterpAMD),
/// `Khr` is SPV_KHR_fragment_shader_barycentric (BaryCoordKHR and PerVertexKHR), `None` is a host
/// with neither (nothing declares a barycentric; the pair keeps the old module).
enum class BarycentricMode : unsigned char {
    None,
    Amd,
    Khr,
};

/// One SPI_PS_INPUT_CNTL slot as the v2 fragment module needs it: the location the old module
/// binds the interpolant at (SPI_PS_INPUT_CNTL_n.OFFSET) and the two flags that change what the
/// old module reads instead of an interpolated value.
struct FragmentInput {
    u32 location = 0;     ///< SPI_PS_INPUT_CNTL_n.OFFSET (the old module's input location)
    u8 default_value = 0; ///< DEFAULT_VALUE: the constant an IsDefault slot returns
    bool is_default = false; ///< USE_DEFAULT without FLAT_SHADE: P2 writes a constant
    bool is_flat = false;    ///< FLAT_SHADE: the slot is read flat (MOV) or as a flat input (P2)
    /// USE_DEFAULT with FLAT_SHADE: V_INTERP_MOV reads the per-vertex value without the P0 delta
    /// (vector_interpolation.cpp V_INTERP_MOV_F32).
    bool is_passthrough = false;

    bool operator==(const FragmentInput&) const noexcept = default;
};

/// The fragment program's draw state: the SPI_PS_INPUT_ADDR allocations the old frontend's
/// prologue writes into the first VGPRs, the SPI_PS_INPUT_ENA values that fill an allocated slot
/// with zero instead of the builtin, and the SPI_PS_INPUT_CNTL locations/defaults the VINTRP
/// inputs are read from. All of it is module content, so a module cache key must include every
/// field. `barycentrics` selects the barycentric builtins (AMD's explicit vertex parameters or
/// the KHR fragment barycentrics): the old prologue only writes them on hosts with one of the
/// two, and a host with neither leaves those VGPRs as the undef the old prologue left (it
/// interpolates the smooth input itself, so the partial is only named as a VINTRP source).
struct FragmentStageInfo {
    bool persp_sample = false;   ///< SPI_PS_INPUT_ADDR allocations, in prologue order
    bool persp_center = false;
    bool persp_centroid = false;
    bool persp_pull_model = false;
    bool linear_sample = false;
    bool linear_center = false;
    bool linear_centroid = false;
    bool line_stipple = false;   ///< occupies a VGPR; the old prologue writes nothing there
    /// Dual source blending: the draw's blend factors read a second colour source, so the two
    /// MRT exports are the two sources of render target 0 (SPIR-V Location 0, Index 0/1), as the
    /// old backend's DefineOutputs does.
    bool dual_source_blending = false;
    bool pos_x = false;
    bool pos_y = false;
    bool pos_z = false;
    bool pos_w = false;
    bool front_face = false;
    bool ancillary = false;
    bool sample_coverage = false;
    bool en_pos_x = false; ///< SPI_PS_INPUT_ENA: the allocated slot is not zero
    bool en_pos_y = false;
    bool en_pos_z = false;
    bool en_pos_w = false;
    bool en_front_face = false;
    bool en_ancillary = false;
    bool en_sample_coverage = false;
    bool front_face_all_bits = false; ///< SPI_BARYC_CNTL.FRONT_FACE_ALL_BITS
    u32 num_samples = 1;              ///< only the coverage value, clamped to 1..16
    u32 num_inputs = 0;               ///< SPI_PS_IN_CONTROL.NUM_INTERP
    std::array<FragmentInput, 32> inputs{};
    /// SPV_AMD_shader_explicit_vertex_parameter (Amd), SPV_KHR_fragment_shader_barycentric
    /// (Khr) or neither (None): which builtins the barycentric VGPRs come from, and whether a
    /// per-vertex input is ExplicitInterpAMD or PerVertexKHR. Module content.
    BarycentricMode barycentrics = BarycentricMode::None;
    /// The host has barycentrics but no AMD explicit vertex parameters: V_INTERP_P1/P2
    /// interpolate from the per-vertex values by hand (the old frontend's
    /// needs_manual_interpolation, vector_interpolation.cpp), and every smooth interpolant is a
    /// PerVertexKHR array. Module content.
    bool manual_interpolation = false;
    /// The host has no barycentrics (Pascal): the module scales a truncation of an interpolated
    /// input by 1 + 2^-16 before it (the old backend's interpolated_integer_pass), so an integer
    /// attribute NVIDIA interpolates to 0.99999994 still truncates to its vertex value. Module
    /// content.
    bool integer_interpolation_fix = false;
    /// The vertex stage writes clip distances as a varying at Location 0 (the old backend's
    /// needs_clip_distance_emulation): this module reads it, shifts every other input by one
    /// location and demotes the invocation where a distance is negative. Module content.
    bool clip_distance_emulation = false;
    bool motion_vectors = false; ///< object motion vectors (Shader::MotionVectors::Output)
    /// The plan's Image slots whose T# is not the default non-arrayed 2-D float form. Empty for
    /// the usual program: the generator then declares every image exactly as before.
    std::vector<ImageSpecialization> images;
    /// The plan's Sampler slots whose S# forces unnormalized coordinates or a software degamma.
    /// Empty for the usual program (the module samples with the bound S# unchanged).
    std::vector<SamplerSpecialization> samplers;
    /// BB_V2_BINDLESS_ALL: the module may put every sampled image (1-D/3-D/cube/integer too) in
    /// a set-1 array. Module content: part of the stage hash and of the saved-input record.
    bool bindless_all = false;

    bool operator==(const FragmentStageInfo&) const noexcept = default;
};

/// One fetch-shader attribute the vertex program reads as a Vulkan vertex input. The module
/// declares a vec4 input of the V# number format's class at `location` (the fetch attribute's
/// semantic: the old pipeline's vertex input state binds the same locations) and reproduces the
/// fetch shader's load: the DST_SEL swizzle applied to the number-converted components, written
/// to the destination VGPRs.
struct VertexInputAttribute {
    u32 location = 0;  ///< Vulkan input location (the fetch attribute's semantic)
    u32 dest_vgpr = 0; ///< first VGPR the fetch shader writes (four dwords)
    Gcn::NumberFormat number_format = Gcn::NumberFormat::Float; ///< the input variable's class
    Gcn::NumberConversion number_conversion = Gcn::NumberConversion::None;
    Gcn::CompMapping swizzle = Gcn::IdentityMapping;

    bool operator==(const VertexInputAttribute&) const noexcept = default;
};

/// BB_V2_READY_VERTEX_PULL: one fetch-shader attribute the Ready vertex module loads itself
/// through the guest page table instead of a Vulkan vertex input. Everything here is fetch-shader
/// code (where the V# lives, the load's offset, index and typed format), never V# contents: the
/// module reads the V# at run time and decodes its data/number format and DST_SEL, so one module
/// serves every vertex format and needs no per-draw vertex state on the CPU (the same property
/// a precompiled or device-generated draw needs).
struct PulledVertexAttribute {
    u8 dest_vgpr = 0;     ///< first VGPR the fetch shader writes (four dwords)
    u8 sgpr_base = 0;     ///< user-data register pair holding the V# table pointer
    u8 dword_offset = 0;  ///< the V#'s dword offset in that table
    u8 inst_offset = 0;   ///< the load's byte offset
    u8 instance_data = 0; ///< Shader::Gcn::VertexAttribute::InstanceIdType
    u8 data_format = 0;   ///< typed load (TBUFFER): the instruction's formats, else 0
    u8 num_format = 0;
    /// BB_V2_READY_PULL_DST_SEL: the draw's V# DST_SEL, packed 3 bits per component. The stage
    /// hash carries it, so a folded decoder emits the selects as constants instead of reading
    /// the V# word at run time. `static_dst_sel` tells the decoder which form this is; both stay
    /// zero otherwise and keep the old module hash.
    u16 dst_sel = 0;
    bool static_dst_sel = false;

    bool operator==(const PulledVertexAttribute&) const noexcept = default;
};

/// The vertex program's draw state besides its code: the fetch attributes (input locations,
/// types, conversions) and the old frontend's prologue and epilogue registers. All of it is
/// module content, so a module cache key must include every field.
struct VertexStageInfo {
    static constexpr u32 NoSgpr = ~0u;

    std::vector<VertexInputAttribute> attributes;
    /// BB_V2_READY_VERTEX_PULL (Ready modules only): the fetch attributes loaded by the module
    /// itself; `attributes` is empty then and the module declares no vertex inputs.
    std::vector<PulledVertexAttribute> pulled;
    u32 num_input_vgprs = 0;       ///< VGPR_COMP_CNT: v0..v3 are written up to this count
    u32 step_rate_0 = 0;           ///< VGT_INSTANCE_STEP_RATE_0 (v1)
    u32 step_rate_1 = 0;           ///< VGT_INSTANCE_STEP_RATE_1 (v2)
    bool depth_negative_one_to_one = false; ///< the [-1,1] -> [0,1] position epilogue
    bool clip_disabled = false;    ///< the window -> clip space position epilogue
    /// The draw passes a base vertex (an SPI_SHADER_USER_DATA SGPR) and the fetch shader does
    /// not add it: v0 is the vertex index without the base, as the old prologue computes it.
    bool subtract_base_vertex = false;
    /// The same for the base instance and v3.
    bool subtract_base_instance = false;
    /// The user-data SGPRs the old prologue overwrites with the Vulkan draw parameters; a
    /// program reading them sees the builtin value, not the captured user data.
    u32 base_vertex_sgpr = NoSgpr;
    u32 base_instance_sgpr = NoSgpr;
    u32 max_viewport_width = 0;  ///< the clipping-disabled epilogue's window scale
    u32 max_viewport_height = 0;
    /// PA_CL_VS_OUT_CNTL as the draw maps it onto POS1..POS3 (VertexExportMapFromControl); a
    /// module with an EXP to 13..15 needs it to know whether a component is the point size, a
    /// layer, a viewport index or a clip/cull distance.
    VertexExportMap exports;
    /// Object motion vectors (Shader::MotionVectors): the module writes its final clip position
    /// to the positions buffer and reads the previous frame's, both through buffer device
    /// addresses. The addresses are baked into the module (the old backend does the same), so
    /// they are module content and the key must include them.
    bool motion_vectors = false;
    u64 motion_params_address = 0;
    u64 motion_positions_address = 0;
    /// BB_V2_JITTER_SHADER: per-pass NDC jitter vec2<f32> loaded from this BDA buffer and added to
    /// gl_Position.xy * w in the vertex epilogue (after EmitVertexMotion) for Scene3D/Skybox stages.
    bool scene_jitter = false;
    u64 scene_jitter_address = 0;
    /// PA_CL_CLIP_CNTL.UCP_ENA: the user clip planes the draw enables (bits 0..5). The module
    /// writes dot(position, plane) into gl_ClipDistance[p], as the old frontend's
    /// LowerUserClipPlanes does (the plane's four raw float dwords are module content).
    u8 user_clip_plane_mask = 0;
    /// The vertex stage writes clip distances as a varying at Location 0 instead of the built-in
    /// (the old backend's needs_clip_distance_emulation): every other output moves one location
    /// up and the module declares the varying even when no distance is written (the fragment
    /// stage discards by its zero-initialised components). Module content.
    bool clip_distance_emulation = false;
    std::array<std::array<u32, 4>, 6> user_clip_planes{};
    /// See FragmentStageInfo::images.
    std::vector<ImageSpecialization> images;
    /// See FragmentStageInfo::samplers.
    std::vector<SamplerSpecialization> samplers;

    bool operator==(const VertexStageInfo&) const noexcept = default;
};

/// Stage::Geometry builds the geometry module of an ES+GS pipeline: its ES-ring reads (MUBUF
/// loads with both coherence bits) are the arrayed inputs the export stage writes, S_SENDMSG's
/// GS emit/cut are OpEmitVertex/OpEndPrimitive, and its GS-VS ring stores are the outputs the
/// copy shader reads, at the locations `geometry` maps them to. `geometry` is draw state
/// (topology, output count, the copy shader map) and is required for Stage::Geometry; without
/// it the program is refused with reason `geometry_state` rather than built with guessed
/// outputs. The map is the copy shader's attr_map: ring byte offset of the first output vertex
/// to attribute location/component (see Shader::ParseCopyShader), the same information the old
/// frontend's RingAccessElimination consumes (ir/passes/ring_access_elimination.cpp).
///
/// `subgroup_size` is the actual pipeline stage's subgroup size (32 or 64). Graphics
/// uses one subgroup as its logical wave: at size 32, EXEC/VCC have no upper-half lanes,
/// MBCNT_HI contributes zero, and explicit cross-half ReadLane is refused. There is no Vulkan
/// workgroup joining arbitrary graphics invocations into a guest wave64.
///
/// Compute preserves the GCN wave64 at either size. At size 32, lane64 is linear
/// LocalInvocationId modulo 64, and ballot/shuffle exchange through a separate Workgroup
/// scratch array (4 bytes per invocation, padded to 64). This does not consume guest LDS
/// addresses. Lane regions stay selects. Additional workgroup barriers require uniform
/// control: a single logical wave is supported; multi-wave control with collectives is
/// refused until workgroup uniformity can be proved. Straight-line multi-wave programs and
/// programs without wave collectives are supported. DS_SWIZZLE stays within each 32-lane
/// half, using the same exchange on split compute waves. Append/consume aggregate a whole
/// logical wave before the elected lane updates GDS.
///
/// A compute program requires dispatch state (`compute`): LocalSize, TGID SGPRs and the
/// guest LDS window are module content. The runtime must match this size to the pipeline's
/// actual subgroup requirement and account for the additional scratch in the shared-memory
/// limit. Other sizes are refused. Native subgroup operations require the corresponding
/// Vulkan subgroup feature bits in the stage.
///
/// Stage::Export and Stage::Local build the vertex-class module of a geometry or hull pipeline
/// (see IsVertexClass). Export writes gl_Position for the first 16 bytes of the ES ring and one
/// parameter output per following 16 bytes, from buffer stores that carry both coherence bits
/// (the ring); other stores stay guest-memory writes. Export keeps the old frontend's parameter
/// numbering (parameter N -> location N). Local writes one output per 16-byte group of the
/// patch-relative LDS offset, from stores whose address folds with the driver's zero patch base
/// (V1 in the GCN local prologue); that offset is the location. A store whose address still
/// depends on a vertex attribute is refused. The consuming geometry or hull stage declares its
/// inputs at those locations; this is the v2 interface, not the old backend's LS output array.
/// Stage::Domain builds the tessellation-evaluation module of an LS+HS+DS pipeline: V0/V1 are
/// the tessellation coordinates (`gl_TessCoord.xy`, the old frontend's TessellationEvaluationPoint
/// U/V), V2 is the patch id within the group, which the old frontend pins to 0 because Vulkan
/// evaluates one patch per invocation, and V3 is `gl_PrimitiveID`. LDS reads become the input
/// patch (the hull shader's output control points) or per-patch attributes. The address is
/// evaluated with the tessellation-constants reads folded to `TessellationInfo::constants`, the
/// patch id replaced by 0 and the region bases removed; a control-point read then indexes the
/// arrayed input patch, a per-patch read must fold to a constant attribute. EXP writes
/// gl_Position and the parameter locations as in a vertex program.
///
/// Stage::Fragment builds the fragment module of a VS+PS pair: the entry VGPRs its prologue
/// writes are produced from the draw state in `fragment` (SPI_PS_INPUT_ADDR/ENA and the
/// SPI_PS_INPUT_CNTL locations), and VINTRP reads the input at the location the old module binds
/// with the interpolation qualifier its source VGPR selects. Without `fragment` the fragment
/// program is refused (`fragment_state`) instead of built with a guessed interface.
///
/// Stage::Hull builds the control-point pass of an LS+HS+DS pipeline. V0 is gl_PrimitiveID,
/// V1 the packed patch id (0) and invocation id (gl_InvocationID << 8; zero for a passthrough
/// shader), and the LDS accesses are classified by the region-base constants they reach: input
/// control points (the arrayed input patch), output control points (the invocation's own output,
/// or a read of the patch) and per-patch attributes (Patch storage). The tessellation-constants
/// reads fold to `TessellationInfo::constants`; the region bases (HsNumPatch, HsOutputBase,
/// PatchConstBase) fold to zero, as the old frontend replaces them, so an address is already
/// relative to its region. A buffer store is the tessellation-factor buffer when its scalar
/// offset reads `factor_buffer_sgpr` (the draw's VGT_TF_MEMORY_BASE); the rest of the address is
/// the factor index (outer 0..3, then inner 0..1). A passthrough hull shader
/// (output_control_points 1) writes no control points, so the module copies the input patch to
/// the output array and runs OutputVertices = input_control_points. Dynamic factor addresses and
/// dynamic per-patch offsets are refused rather than written to a guessed location.
/// BB_V2_BINDLESS: the set-1 arrays and the dense ordinal the module uses for one sampled image
/// or sampler. `image_count`/`sampler_count` are the plan's counts (the push block layout); the
/// module's array lengths are the ABI capacities. Null info: the per-slot descriptors of ABI v2.
struct BindlessInfo {
    u32 image_count = 0;
    u32 sampler_count = 0;
    u32 image_binding = 0;
    u32 sampler_binding = 0;
    u32 push_offset = 0;
};

/// Whether the plan's images and samplers can live in the set-1 arrays: a fragment stage whose
/// sampled images fit the ABI push block. `images` (the stage's specializations, may be null)
/// decides which images keep their set-0 descriptor: a 1-D/3-D/cube/integer image is bound
/// directly while the stage's other images stay in the arrays.
[[nodiscard]] bool BindlessCompatible(const Plan::Plan& plan, Stage stage,
                                      const std::vector<ImageSpecialization>* images,
                                      bool all);
[[nodiscard]] BindlessInfo BindlessInfoFor(const Plan::Plan& plan);

/// BB_V2_TABLE: the plan can read every V# buffer from the per-draw row: written/atomic
/// accesses require `allow_writable` (range-guarded PhysicalStorageBuffer stores/atomics),
/// formatted accesses require `allow_formatted` (SPIR-V buffer format unpacking via BDA), and
/// the plan stays within AbiV2::TableBuffers. Images and samplers are unaffected.
[[nodiscard]] bool TableCompatible(const Plan::Plan& plan, bool allow_writable = false,
                                   bool allow_formatted = false);

/// BB_V2_READY_GEOM_TESS: true when every memory instruction referencing `slot` in `program` is
/// lowered directly onto stage I/O (Hull tess-factor stores, Export ring stores, Geometry ring
/// loads/stores) and never reads or writes guest memory at run time.
[[nodiscard]] bool IsLoweredStageBufferResource(const Ir::Program& program, const Plan::Plan& plan,
                                                Stage stage, u32 slot) noexcept;

/// `program_hash` is the GCN program identity the caller caches the module under. A non-zero
/// hash is written into the debug section as the OpSource file name
/// `GCN_<VS|PS|CS|GS|HS|DS|ES|LS>_<16 hex>`, the identity a shader-mod layer can match across
/// translator revisions (the module bytes change, the program name does not). Zero emits no
/// OpSource, so compile-only callers keep their current modules.
[[nodiscard]] bool Generate(const Ir::Program& program, const Cfg::Program& cfg,
                            const Cfg::Dominators& dominators, const Cfg::Tree& tree,
                            const Plan::Plan& plan, Stage stage, std::vector<u32>& out,
                            Error* error = nullptr,
                            const VertexExportMap* exports = nullptr,
                            u32 subgroup_size = 0, const ComputeInfo* compute = nullptr,
                            const GeometryInfo* geometry = nullptr,
                            const TessellationInfo* tess = nullptr,
                            u32 user_data_binding = 65535,
                            const VertexStageInfo* vertex = nullptr,
                            const FragmentStageInfo* fragment = nullptr,
                            u32 user_data_mask = 0, bool user_data_vertex = false,
                            bool buffer_offsets = true, const FloatModes* float_modes = nullptr,
                            const Inject::Program* injection = nullptr,
                            const BindlessInfo* bindless = nullptr, bool table = false,
                            bool table_draw_id = false, u64 program_hash = 0,
                            const ReadyInfo* ready = nullptr,
                            Plan::VsRole vs_role = Plan::VsRole::Unknown,
                            const Plan::UpscaleHints* upscale = nullptr);

} // namespace GcnV2::Spirv
