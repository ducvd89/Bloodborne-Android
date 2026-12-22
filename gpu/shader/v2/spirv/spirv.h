// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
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
#include "shader/frontend/tessellation.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"

namespace Gcn {
struct VsOutputControl;
}

namespace GcnV2::Spirv {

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

/// VGPRs before the coordinates in an IMAGE_SAMPLE VADDR, per the GCN ISA "VGPR usage":
/// [offsets] [bias] [compare] [derivatives] coordinates [lod | clamp]. The derivative block is
/// four dwords: dx.xy then dy.xy for the 2-D images this ABI declares.
[[nodiscard]] constexpr u32 ImageModifierWords(u32 mods) noexcept {
    u32 words = 0;
    words += (mods & MimgBit(GcnV2::MimgModifier::Offset)) != 0 ? 1u : 0u;
    words += (mods & MimgBit(GcnV2::MimgModifier::LodBias)) != 0 ? 1u : 0u;
    words += (mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0 ? 1u : 0u;
    words += (mods & MimgBit(GcnV2::MimgModifier::Derivative)) != 0 ? 4u : 0u;
    return words;
}

[[nodiscard]] const char* StageName(Stage stage) noexcept;

struct Error {
    std::string reason; ///< short category used by the corpus report
    std::string detail; ///< the opcode, pc or other context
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

/// One SPI_PS_INPUT_CNTL slot as the v2 fragment module needs it: the location the old module
/// binds the interpolant at (SPI_PS_INPUT_CNTL_n.OFFSET) and the two flags that change what the
/// old module reads instead of an interpolated value.
struct FragmentInput {
    u32 location = 0;     ///< SPI_PS_INPUT_CNTL_n.OFFSET (the old module's input location)
    u8 default_value = 0; ///< DEFAULT_VALUE: the constant an IsDefault slot returns
    bool is_default = false; ///< USE_DEFAULT without FLAT_SHADE: P2 writes a constant
    bool is_flat = false;    ///< FLAT_SHADE: V_INTERP_MOV (refused by Slice as interp_mode)

    bool operator==(const FragmentInput&) const noexcept = default;
};

/// The fragment program's draw state: the SPI_PS_INPUT_ADDR allocations the old frontend's
/// prologue writes into the first VGPRs, the SPI_PS_INPUT_ENA values that fill an allocated slot
/// with zero instead of the builtin, and the SPI_PS_INPUT_CNTL locations/defaults the VINTRP
/// inputs are read from. All of it is module content, so a module cache key must include every
/// field. `supports_amd` selects the barycentric builtins: the old prologue only writes them on
/// hosts with SPV_AMD_shader_explicit_vertex_parameter, and a pair on another host keeps the old
/// module (ShaderV2::PairCompatible).
struct FragmentStageInfo {
    bool persp_sample = false;   ///< SPI_PS_INPUT_ADDR allocations, in prologue order
    bool persp_center = false;
    bool persp_centroid = false;
    bool persp_pull_model = false;
    bool linear_sample = false;
    bool linear_center = false;
    bool linear_centroid = false;
    bool line_stipple = false;   ///< occupies a VGPR; the old prologue writes nothing there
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
    bool supports_amd = false; ///< SPV_AMD_shader_explicit_vertex_parameter for the barycentrics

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

/// The vertex program's draw state besides its code: the fetch attributes (input locations,
/// types, conversions) and the old frontend's prologue and epilogue registers. All of it is
/// module content, so a module cache key must include every field.
struct VertexStageInfo {
    static constexpr u32 NoSgpr = ~0u;

    std::vector<VertexInputAttribute> attributes;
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
/// `subgroup_size` is the device's subgroup size. DS_SWIZZLE_B32's bitmask mode permutes lanes
/// inside each 32-lane half of a GCN wave; subgroup shuffles cannot cross a subgroup, so the
/// lowering is only valid when the subgroup is exactly 32 or 64 lanes. With 64 both halves are
/// in one subgroup and the index keeps them apart, with 32 each half is its own subgroup. The
/// default 0 means "unknown" and refuses any program that uses DS_SWIZZLE_B32 (wave_size), as
/// does any other size; the runtime must pass
/// VkPhysicalDeviceSubgroupProperties::subgroupSize and only use such a pipeline when the
/// subgroup supports VK_SUBGROUP_FEATURE_SHUFFLE_BIT in the shader's stage.
///
/// DS_APPEND/DS_CONSUME are lowered with a subgroup ballot and a shuffle, and need a 64-lane
/// subgroup (wave_size otherwise). Besides requiredSubgroupSize = 64, the runtime must only use
/// such a pipeline when the stage supports VK_SUBGROUP_FEATURE_BALLOT_BIT and
/// VK_SUBGROUP_FEATURE_SHUFFLE_BIT.
///
/// A compute program additionally needs the dispatch register state (`compute`, required for
/// Stage::Compute and ignored otherwise): LocalSize, the TGID SGPRs and the LDS window are all
/// module content. The slice assumes a 64-lane wave, as the old pipeline does with
/// VkPipelineShaderStageRequiredSubgroupSizeCreateInfo{64} (render/pipeline.cpp): the runtime
/// must create the pipeline with requiredSubgroupSize = 64. On a device without subgroup-size
/// control the compute program is refused (wave_size), not compiled for another wave size.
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
                            bool buffer_offsets = true);

} // namespace GcnV2::Spirv
