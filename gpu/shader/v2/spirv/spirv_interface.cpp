// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: the shader interface. Vertex VGPR entry values are the fetch
// shader's attributes (location = the fetch attribute's semantic, the old backend's vertex input
// state) or the old prologue's vertex/instance ids; fragment VINTRP attributes are
// location = attribute vectors decorated with the qualifier their P2 VGPR or flat MOV names
// (smooth/no-perspective, centroid/sample, flat). EXP targets become gl_Position,
// gl_FragDepth or numbered color/parameter outputs.
#include <algorithm>
#include <array>
#include <bit>
#include <utility>

#include "shader/abi_v2/bindings.h"
#include "shader/abi_v2/bindless.h"
#include "shader/abi_v2/mod_params.h"
#include "shader/v2/inject.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::VertexInputVar(u32 vgpr) {
    const u32 location = vgpr / 4;
    if (const auto it = vertex_inputs_.find(location); it != vertex_inputs_.end()) {
        return it->second;
    }
    const Sirit::Id type = Vec(T(Basic::F32), 4);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Input, type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::Input);
    module_.Name(var, "attribute_" + std::to_string(location));
    module_.Decorate(var, spv::Decoration::Location, location);
    vertex_inputs_.emplace(location, var);
    AddInterface(var);
    return var;
}

Sirit::Id Builder::InterpInputVar(u32 location, InterpPrimary primary, InterpAux aux) {
    if (const auto it = interp_inputs_.find(location); it != interp_inputs_.end()) {
        const auto qualifier = interp_input_qualifiers_.find(location);
        if (qualifier != interp_input_qualifiers_.end() &&
            (qualifier->second.first != primary || qualifier->second.second != aux)) {
            // One SPIR-V input variable per Location: two readers that ask for different
            // decorations cannot both be named by this interface.
            Fail("interp_location_conflict", std::to_string(location));
        }
        return it->second;
    }
    // An emulated clip distance varying takes Location 0 (the old backend's cldist_attr0), so
    // every interpolant is declared one location past the draw's SPI_PS_INPUT_CNTL.OFFSET.
    const u32 declared =
        location + (fragment_ != nullptr && fragment_->clip_distance_emulation ? 1u : 0u);
    if (declared >= 32) {
        // The shift takes one of the 32 vec4 locations; a game input at 31 would land at 32,
        // which no Vulkan device has.
        Fail("interp_location", std::to_string(location));
        return Sirit::Id{};
    }
    if (table_draw_id_ && declared == ::Shader::AbiV2::TableRowLocation) {
        // The table row travels in this location; a game input here would collide with it (and
        // the pair is refused instead of guessing which one the validator would reject).
        Fail("table_row_location", std::to_string(location));
        return Sirit::Id{};
    }
    const Sirit::Id value_type = Vec(T(Basic::F32), 4);
    const bool per_vertex = primary == InterpPrimary::PerVertex;
    // A per-vertex input is the three vertices' values of one attribute (the old backend's
    // input_params[slot].is_array); one location still matches the vertex stage's vec4 output.
    const Sirit::Id type =
        per_vertex ? module_.TypeArray(value_type, ConstU32(3u)) : value_type;
    const Sirit::Id pointer = Ptr(spv::StorageClass::Input, type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::Input);
    module_.Name(var, "param_in_" + std::to_string(declared));
    module_.Decorate(var, spv::Decoration::Location, declared);
    if (per_vertex) {
        if (fragment_->barycentrics == BarycentricMode::Amd) {
            module_.AddExtension("SPV_AMD_shader_explicit_vertex_parameter");
            module_.Decorate(var, spv::Decoration::ExplicitInterpAMD);
        } else {
            module_.AddExtension("SPV_KHR_fragment_shader_barycentric");
            module_.AddCapability(spv::Capability::FragmentBarycentricKHR);
            module_.Decorate(var, spv::Decoration::PerVertexKHR);
        }
    } else if (primary == InterpPrimary::NoPerspective) {
        module_.Decorate(var, spv::Decoration::NoPerspective);
    } else if (primary == InterpPrimary::Flat) {
        module_.Decorate(var, spv::Decoration::Flat);
    }
    if (aux == InterpAux::Centroid) {
        module_.Decorate(var, spv::Decoration::Centroid);
    } else if (aux == InterpAux::Sample) {
        // The Sample decoration is what asks the driver for per-sample interpolation; the
        // validator rejects it without SampleRateShading (a fragment input, so no other use
        // adds the capability).
        module_.AddCapability(spv::Capability::SampleRateShading);
        module_.Decorate(var, spv::Decoration::Sample);
    }
    interp_input_qualifiers_.emplace(location, std::make_pair(primary, aux));
    interp_inputs_.emplace(location, var);
    AddInterface(var);
    return var;
}

namespace {

/// The VGPRs SPI_PS_INPUT_ADDR allocates for barycentrics, in prologue order. The old prologue
/// advances the destination VGPR past every allocation even when the host has no barycentric
/// builtins, so the scalar slots below start after this count.
u32 BarycentricVgprCount(const FragmentStageInfo& fs) {
    u32 count = 0;
    count += fs.persp_sample ? 2u : 0u;
    count += fs.persp_center ? 2u : 0u;
    count += fs.persp_centroid ? 2u : 0u;
    count += fs.persp_pull_model ? 3u : 0u;
    count += fs.linear_sample ? 2u : 0u;
    count += fs.linear_center ? 2u : 0u;
    count += fs.linear_centroid ? 2u : 0u;
    count += fs.line_stipple ? 1u : 0u;
    return count;
}

/// Whether `vgpr` is a barycentric prologue slot and which attribute it holds. `first` is the
/// VGPR of its I component (or of the pull model's first component).
bool BarycentricAt(const FragmentStageInfo& fs, u32 vgpr, BaryKind& kind, u32& component,
                   u32& first) {
    u32 at = 0;
    const auto pair = [&](bool allocated, BaryKind name) {
        if (!allocated) {
            return false;
        }
        if (vgpr == at || vgpr == at + 1) {
            kind = name;
            component = vgpr - at;
            first = at;
            return true;
        }
        at += 2;
        return false;
    };
    if (pair(fs.persp_sample, BaryKind::SmoothSample) ||
        pair(fs.persp_center, BaryKind::Smooth) ||
        pair(fs.persp_centroid, BaryKind::SmoothCentroid)) {
        return true;
    }
    if (fs.persp_pull_model) {
        if (vgpr >= at && vgpr < at + 3) {
            kind = BaryKind::PullModel;
            component = vgpr - at;
            first = at;
            return true;
        }
        at += 3;
    }
    if (pair(fs.linear_sample, BaryKind::NoPerspSample) ||
        pair(fs.linear_center, BaryKind::NoPersp) ||
        pair(fs.linear_centroid, BaryKind::NoPerspCentroid)) {
        return true;
    }
    if (fs.line_stipple && vgpr == at) {
        kind = BaryKind::LineStipple;
        component = 0;
        first = at;
        return true;
    }
    return false;
}

/// The AMD builtin a BaryKind reads (the SPV_AMD_shader_explicit_vertex_parameter form).
spv::BuiltIn AmdBuiltin(BaryKind kind) {
    switch (kind) {
    case BaryKind::Smooth:
        return spv::BuiltIn::BaryCoordSmoothAMD;
    case BaryKind::SmoothCentroid:
        return spv::BuiltIn::BaryCoordSmoothCentroidAMD;
    case BaryKind::SmoothSample:
        return spv::BuiltIn::BaryCoordSmoothSampleAMD;
    case BaryKind::NoPersp:
        return spv::BuiltIn::BaryCoordNoPerspAMD;
    case BaryKind::NoPerspCentroid:
        return spv::BuiltIn::BaryCoordNoPerspCentroidAMD;
    case BaryKind::NoPerspSample:
        return spv::BuiltIn::BaryCoordNoPerspSampleAMD;
    case BaryKind::PullModel:
        return spv::BuiltIn::BaryCoordPullModelAMD;
    case BaryKind::LineStipple:
        break;
    }
    // A line-stipple slot has no builtin (the emitter returns undef before asking); this is the
    // component the frontend's vgpr_to_interp maps it to so the switch stays total.
    return spv::BuiltIn::BaryCoordSmoothAMD;
}

/// The interpolation the old backend derives from a barycentric VGPR
/// (vector_interpolation.cpp, InterpolationOf).
void QualifierOf(BaryKind kind, InterpPrimary& primary, InterpAux& aux) {
    switch (kind) {
    case BaryKind::Smooth:
    case BaryKind::PullModel:
        primary = InterpPrimary::Smooth;
        aux = InterpAux::None;
        break;
    case BaryKind::SmoothCentroid:
        primary = InterpPrimary::Smooth;
        aux = InterpAux::Centroid;
        break;
    case BaryKind::SmoothSample:
        primary = InterpPrimary::Smooth;
        aux = InterpAux::Sample;
        break;
    case BaryKind::NoPersp:
        primary = InterpPrimary::NoPerspective;
        aux = InterpAux::None;
        break;
    case BaryKind::NoPerspCentroid:
        primary = InterpPrimary::NoPerspective;
        aux = InterpAux::Centroid;
        break;
    case BaryKind::NoPerspSample:
        primary = InterpPrimary::NoPerspective;
        aux = InterpAux::Sample;
        break;
    case BaryKind::LineStipple:
        primary = InterpPrimary::Smooth;
        aux = InterpAux::None;
        break;
    }
}

} // namespace

bool Builder::CollectInterpQualifiers() {
    if (stage_ != Stage::Fragment || fragment_ == nullptr) {
        return true;
    }
    for (const Ir::MemInfo& mem : program_.mem) {
        if (mem.kind != Ir::MemKind::Interp) {
            continue;
        }
        if (mem.attr >= 32) {
            return Fail("interp_attr", std::to_string(mem.attr));
        }
        if (mem.attr >= fragment_->num_inputs) {
            return Fail("interp_slot", std::to_string(mem.attr));
        }
        const FragmentInput& input = fragment_->inputs[mem.attr];
        if (mem.interp_mode == 2) {
            // V_INTERP_MOV_F32 reads one vertex's value. A FLAT_SHADE slot takes the host's Flat
            // input (the vertices agree there); without it only the per-vertex arrays hold the
            // selected vertex and P0.
            if (input.is_default) {
                // The old translator has no USE_DEFAULT branch in MOV: it does not declare the
                // input, so the value cannot be named.
                return Fail("interp_default_mov", std::to_string(mem.attr));
            }
            if (!input.is_flat) {
                // A host with barycentrics reads the three per-vertex values itself
                // (EmitInterp's manual path, the old frontend's V_INTERP_MOV_F32); there is no
                // host interpolant to name, so the slot needs no qualifier.
                if (!fragment_->manual_interpolation) {
                    return Fail("interp_pervertex", std::to_string(mem.attr));
                }
                continue;
            }
            interp_qualifiers_[mem.attr] = {InterpPrimary::Flat, InterpAux::None};
            interp_qualifier_set_[mem.attr] = 1;
            continue;
        }
        if (mem.interp_mode != 1) {
            continue; // P1 writes nothing; P2 below records the qualifier
        }
        if (!input.is_default && input.is_flat) {
            // The hardware interpolates a flat slot at the provoking vertex; the P2 form only
            // names the barycentric the smooth paths use, so there is no qualifier to record.
            continue;
        }
        BaryKind kind{};
        u32 component = 0;
        u32 first = 0;
        if (!BarycentricAt(*fragment_, mem.interp_source, kind, component, first)) {
            // The old translator's vgpr_to_interp has no entry for this register and aborts;
            // refusing the module is the equivalent of never binding that pair.
            return Fail("interp_source", std::to_string(mem.interp_source));
        }
        InterpPrimary primary{};
        InterpAux aux{};
        QualifierOf(kind, primary, aux);
        interp_qualifiers_[mem.attr] = {primary, aux};
        interp_qualifier_set_[mem.attr] = 1;
    }
    return true;
}

bool Builder::EmitFragmentClipDistances() {
    if (stage_ != Stage::Fragment || fragment_ == nullptr ||
        !fragment_->clip_distance_emulation) {
        return true;
    }
    // The vertex stage writes the emulated clip distances as one vec4 varying at Location 0
    // (DistanceOutput): the old frontend's inject_clip_distance_attributes pass reads the same
    // input and discards where a distance is negative. The zero-initialised vertex output is
    // the "not outside" value for a distance the program does not write.
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id vec4 = Vec(f32, 4);
    const Sirit::Id var = module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, vec4),
                                                   spv::StorageClass::Input);
    module_.Name(var, "cldist_attr0");
    module_.Decorate(var, spv::Decoration::Location, 0u);
    AddInterface(var);
    const Sirit::Id value = module_.OpLoad(vec4, var);
    module_.AddExtension("SPV_EXT_demote_to_helper_invocation");
    module_.AddCapability(spv::Capability::DemoteToHelperInvocation);
    const Sirit::Id zero = ConstF32(0.0f);
    Sirit::Id outside{};
    for (u32 component = 0; component < EmulatedClipDistanceCount; ++component) {
        const Sirit::Id distance = module_.OpCompositeExtract(f32, value, component);
        const Sirit::Id beyond = module_.OpFOrdLessThan(T(Basic::Bool), distance, zero);
        outside = outside.value == 0
                      ? beyond
                      : module_.OpLogicalOr(T(Basic::Bool), outside, beyond);
    }
    // One branch for all four planes, at the top of the program: a lane outside any of them
    // becomes a helper invocation (the old backend's EmitDiscard), so the stores of this
    // invocation are dropped while its derivatives stay defined for the active lanes.
    const Sirit::Id outside_label{module_.OpLabel()};
    const Sirit::Id merge_label{module_.OpLabel()};
    module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
    module_.OpBranchConditional(outside, outside_label, merge_label);
    AddLabel(outside_label);
    module_.OpDemoteToHelperInvocationEXT();
    module_.OpBranch(merge_label);
    AddLabel(merge_label);
    return true;
}

Sirit::Id Builder::FragmentBuiltin(spv::BuiltIn builtin, Sirit::Id type) {
    if (const auto it = fragment_builtin_vars_.find(u32(builtin));
        it != fragment_builtin_vars_.end()) {
        return it->second;
    }
    switch (builtin) {
    case spv::BuiltIn::BaryCoordSmoothAMD:
    case spv::BuiltIn::BaryCoordSmoothCentroidAMD:
    case spv::BuiltIn::BaryCoordSmoothSampleAMD:
    case spv::BuiltIn::BaryCoordNoPerspAMD:
    case spv::BuiltIn::BaryCoordNoPerspCentroidAMD:
    case spv::BuiltIn::BaryCoordNoPerspSampleAMD:
    case spv::BuiltIn::BaryCoordPullModelAMD:
        module_.AddExtension("SPV_AMD_shader_explicit_vertex_parameter");
        break;
    case spv::BuiltIn::BaryCoordKHR:
    case spv::BuiltIn::BaryCoordNoPerspKHR:
        // The KHR barycentrics are one vec3 per (no-)perspective interpolation: three weights,
        // while AMD's builtins carry the two the fragment prologue's I/J pair holds.
        module_.AddExtension("SPV_KHR_fragment_shader_barycentric");
        module_.AddCapability(spv::Capability::FragmentBarycentricKHR);
        break;
    case spv::BuiltIn::SampleId:
    case spv::BuiltIn::SampleMask:
        module_.AddCapability(spv::Capability::SampleRateShading);
        break;
    case spv::BuiltIn::Layer:
        // The old backend declares the render target index input with Capability Geometry.
        module_.AddCapability(spv::Capability::Geometry);
        break;
    default:
        break;
    }
    const Sirit::Id pointer = Ptr(spv::StorageClass::Input, type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::Input);
    switch (builtin) {
    case spv::BuiltIn::FragCoord:
        module_.Name(var, "gl_FragCoord");
        break;
    case spv::BuiltIn::FrontFacing:
        module_.Name(var, "gl_FrontFacing");
        break;
    case spv::BuiltIn::Layer:
        module_.Name(var, "gl_Layer");
        break;
    case spv::BuiltIn::SampleId:
        module_.Name(var, "gl_SampleID");
        break;
    case spv::BuiltIn::SampleMask:
        module_.Name(var, "gl_SampleMaskIn");
        break;
    case spv::BuiltIn::HelperInvocation:
        module_.Name(var, "gl_HelperInvocation");
        break;
    default:
        module_.Name(var, "fs_builtin");
        break;
    }
    module_.Decorate(var, spv::Decoration::BuiltIn, builtin);
    if (builtin == spv::BuiltIn::Layer || builtin == spv::BuiltIn::SampleId) {
        module_.Decorate(var, spv::Decoration::Flat);
    }
    AddInterface(var);
    fragment_builtin_vars_.emplace(u32(builtin), var);
    return var;
}

Sirit::Id Builder::FragmentBarycentricValue(spv::BuiltIn builtin, u32 component) {
    const bool pull_model = builtin == spv::BuiltIn::BaryCoordPullModelAMD;
    const u32 width = pull_model ? 3u : 2u;
    const Sirit::Id var = FragmentBuiltin(builtin, Vec(T(Basic::F32), width));
    const Sirit::Id pointer =
        module_.OpAccessChain(Ptr(spv::StorageClass::Input, T(Basic::F32)), var,
                              ConstU32(component));
    // NoteType before AsU32: As cannot bitcast an id whose type it does not know, and this
    // load is a fresh id. A VGPR entry value is raw bits, so the barycentric must become uint.
    return AsU32(NoteType(module_.OpLoad(T(Basic::F32), pointer), T(Basic::F32)));
}

Sirit::Id Builder::FragmentBarycentricKhr(BaryKind kind, u32 component) {
    if (kind == BaryKind::LineStipple) {
        // The old prologue advances past the slot but writes nothing.
        return Undef(T(Basic::U32));
    }
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id vec3 = Vec(f32, 3);
    const bool nopersp = kind == BaryKind::NoPersp || kind == BaryKind::NoPerspCentroid ||
                         kind == BaryKind::NoPerspSample;
    const Sirit::Id var = FragmentBuiltin(
        nopersp ? spv::BuiltIn::BaryCoordNoPerspKHR : spv::BuiltIn::BaryCoordKHR, vec3);
    if (kind == BaryKind::PullModel) {
        // The old backend's pull model without AMD's builtins: FragCoord.w is 1/W, and the
        // perspective barycentrics times it give I/W and J/W (component 2 is 1/W itself).
        const Sirit::Id inv_w = FragCoordComponent(3u);
        if (component >= 2) {
            return AsU32(inv_w);
        }
        const Sirit::Id ij = NoteType(
            module_.OpCompositeExtract(f32, module_.OpLoad(vec3, var), component + 1), f32);
        // NoteType before AsU32, as in FragmentBarycentricValue: As cannot bitcast an id whose
        // type it does not know, and an untracked float would reach the VGPR phis as a float.
        return AsU32(NoteType(module_.OpFMul(f32, ij, inv_w), f32));
    }
    Sirit::Id value{};
    if (kind == BaryKind::SmoothCentroid || kind == BaryKind::NoPerspCentroid) {
        // The interpolant is the variable itself (the spec's OpInterpolateAtCentroid operand),
        // as the old backend passes it.
        module_.AddCapability(spv::Capability::InterpolationFunction);
        value = module_.OpInterpolateAtCentroid(vec3, var);
    } else if (kind == BaryKind::SmoothSample || kind == BaryKind::NoPerspSample) {
        module_.AddCapability(spv::Capability::InterpolationFunction);
        const Sirit::Id sample = module_.OpLoad(
            T(Basic::U32), FragmentBuiltin(spv::BuiltIn::SampleId, T(Basic::U32)));
        value = module_.OpInterpolateAtSample(vec3, var, sample);
    } else {
        value = module_.OpLoad(vec3, var);
    }
    // AMD's I/J pair is KHR's components 1 and 2: component 0 belongs to the vertex the GCN
    // pair omits (the old backend adds one to the component for the KHR builtins).
    return AsU32(NoteType(module_.OpCompositeExtract(f32, value, component + 1), f32));
}

Sirit::Id Builder::PerVertexInputF32(u32 attr, u32 component, u32 vertex) {
    if (fragment_ == nullptr || attr >= fragment_->inputs.size() || component >= 4 ||
        vertex >= 3) {
        Fail("interp_attr", std::to_string(attr));
        return Undef(T(Basic::F32));
    }
    const Sirit::Id var = InterpInputVar(fragment_->inputs[attr].location,
                                         InterpPrimary::PerVertex, InterpAux::None);
    if (var.value == 0) {
        return Undef(T(Basic::F32));
    }
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, T(Basic::F32)), var, ConstU32(vertex),
        ConstU32(component));
    return NoteType(module_.OpLoad(T(Basic::F32), pointer), T(Basic::F32));
}

Sirit::Id Builder::FragCoordComponent(u32 component) {
    const Sirit::Id var = FragmentBuiltin(spv::BuiltIn::FragCoord, Vec(T(Basic::F32), 4));
    const Sirit::Id pointer =
        module_.OpAccessChain(Ptr(spv::StorageClass::Input, T(Basic::F32)), var,
                              ConstU32(component));
    const Sirit::Id value = NoteType(module_.OpLoad(T(Basic::F32), pointer), T(Basic::F32));
    if (component >= 2) {
        return value;
    }
    // Shaders address native-size textures: on a reduced framebuffer, pixel coordinates are
    // scaled back to the native size (backend/spirv/emit_spirv_context_get_set.cpp).
    const Sirit::Id packed =
        table_ ? TableWord(31u)
               : module_.OpLoad(T(Basic::U32),
                                module_.OpAccessChain(
                                    Ptr(spv::StorageClass::PushConstant, T(Basic::U32)),
                                    PushData(), ConstU32(7u)));
    const Sirit::Id dimension =
        component == 0
            ? module_.OpBitwiseAnd(T(Basic::U32), packed, ConstU32(0xFFFFu))
            : module_.OpShiftRightLogical(T(Basic::U32), packed, ConstU32(16u));
    const Sirit::Id native = ConstU32(component == 0 ? 1920u : 1080u);
    const Sirit::Id safe = module_.OpSelect(
        T(Basic::U32), module_.OpIEqual(T(Basic::Bool), dimension, ConstU32(0u)), native,
        dimension);
    const Sirit::Id scale = module_.OpFDiv(
        T(Basic::F32), module_.OpConvertUToF(T(Basic::F32), native),
        module_.OpConvertUToF(T(Basic::F32), safe));
    return NoteType(module_.OpFMul(T(Basic::F32), value, scale), T(Basic::F32));
}

Sirit::Id Builder::FragmentInputValue(u32 vgpr) {
    const Sirit::Id u32_type = T(Basic::U32);
    if (fragment_ == nullptr) {
        return Undef(u32_type);
    }
    // A barycentric the module cannot fetch (neither SPV_AMD_shader_explicit_vertex_parameter
    // nor SPV_KHR_fragment_shader_barycentric) has no equivalent value here: the old prologue
    // writes one only when the host has one of the two. It advances past the slot and leaves the
    // VGPR as it was, and such a host interpolates the smooth input itself (the P1/P2 form loads
    // the input and never reads the partial), so the VGPR is only ever named as a VINTRP source.
    // Refusing here would cost every smooth fragment program on that host, which is exactly the
    // Pascal case the interpolated-integer fix exists for; the old prologue's unread slot is an
    // undef value, not an error.
    const auto barycentric = [&](BaryKind bary_kind, u32 comp) -> Sirit::Id {
        switch (fragment_->barycentrics) {
        case BarycentricMode::Amd:
            return FragmentBarycentricValue(AmdBuiltin(bary_kind), comp);
        case BarycentricMode::Khr:
            return FragmentBarycentricKhr(bary_kind, comp);
        case BarycentricMode::None:
            return Undef(u32_type);
        }
        return Undef(u32_type);
    };
    BaryKind kind{};
    u32 component = 0;
    u32 first = 0;
    if (BarycentricAt(*fragment_, vgpr, kind, component, first)) {
        switch (kind) {
        case BaryKind::Smooth:
            return barycentric(BaryKind::Smooth, component);
        case BaryKind::SmoothCentroid:
            return barycentric(BaryKind::SmoothCentroid, component);
        case BaryKind::SmoothSample:
            return barycentric(BaryKind::SmoothSample, component);
        case BaryKind::NoPersp:
            return barycentric(BaryKind::NoPersp, component);
        case BaryKind::NoPerspCentroid:
            return barycentric(BaryKind::NoPerspCentroid, component);
        case BaryKind::NoPerspSample:
            return barycentric(BaryKind::NoPerspSample, component);
        case BaryKind::PullModel:
            return barycentric(BaryKind::PullModel, component);
        case BaryKind::LineStipple:
            // The old prologue advances past the slot but writes nothing.
            return Undef(u32_type);
        }
    }
    u32 at = BarycentricVgprCount(*fragment_);
    const auto allocated = [&](bool present, bool enabled, auto&& value) -> Sirit::Id {
        if (!present) {
            return Sirit::Id{};
        }
        if (vgpr != at++) {
            return Sirit::Id{};
        }
        return enabled ? value() : ConstU32(0);
    };
    if (const Sirit::Id value =
            allocated(fragment_->pos_x, fragment_->en_pos_x,
                      [&] { return AsU32(FragCoordComponent(0)); });
        value.value != 0) {
        return value;
    }
    if (const Sirit::Id value =
            allocated(fragment_->pos_y, fragment_->en_pos_y,
                      [&] { return AsU32(FragCoordComponent(1)); });
        value.value != 0) {
        return value;
    }
    if (const Sirit::Id value =
            allocated(fragment_->pos_z, fragment_->en_pos_z,
                      [&] { return AsU32(FragCoordComponent(2)); });
        value.value != 0) {
        return value;
    }
    // pos_w is 1/w (the old prologue's FPRecip), not FragCoord.w.
    if (const Sirit::Id value =
            allocated(fragment_->pos_w, fragment_->en_pos_w,
                      [&] {
                          return AsU32(NoteType(module_.OpFDiv(T(Basic::F32), ConstF32(1.0f),
                                                                FragCoordComponent(3)),
                                                T(Basic::F32)));
                      });
        value.value != 0) {
        return value;
    }
    if (const Sirit::Id value = allocated(
            fragment_->front_face, fragment_->en_front_face,
            [&] {
                const Sirit::Id front =
                    module_.OpLoad(T(Basic::Bool),
                                   FragmentBuiltin(spv::BuiltIn::FrontFacing, T(Basic::Bool)));
                if (fragment_->front_face_all_bits) {
                    return module_.OpSelect(T(Basic::U32), front, ConstU32(1u), ConstU32(0u));
                }
                return AsU32(NoteType(module_.OpSelect(T(Basic::F32), front, ConstF32(1.0f),
                                                       ConstF32(-1.0f)),
                                      T(Basic::F32)));
            });
        value.value != 0) {
        return value;
    }
    if (const Sirit::Id value = allocated(
            fragment_->ancillary, fragment_->en_ancillary,
            [&] {
                // The packed ancillary VGPR: sample index bits 8..11, render target index bits
                // 16..26 (ir/passes/lower_hardware_intrinsics.cpp, LowerPackedAncillary).
                const Sirit::Id sample = module_.OpLoad(
                    T(Basic::U32), FragmentBuiltin(spv::BuiltIn::SampleId, T(Basic::U32)));
                const Sirit::Id layer = module_.OpLoad(
                    T(Basic::U32), FragmentBuiltin(spv::BuiltIn::Layer, T(Basic::U32)));
                const Sirit::Id sample_bits = module_.OpShiftLeftLogical(
                    T(Basic::U32),
                    module_.OpBitwiseAnd(T(Basic::U32), sample, ConstU32(0xFu)), ConstU32(8u));
                const Sirit::Id layer_bits = module_.OpShiftLeftLogical(
                    T(Basic::U32),
                    module_.OpBitwiseAnd(T(Basic::U32), layer, ConstU32(0x7FFu)), ConstU32(16u));
                return module_.OpBitwiseOr(T(Basic::U32), sample_bits, layer_bits);
            });
        value.value != 0) {
        return value;
    }
    if (const Sirit::Id value = allocated(
            fragment_->sample_coverage, fragment_->en_sample_coverage,
            [&] {
                const u32 samples = std::clamp<u32>(fragment_->num_samples, 1u, 16u);
                Sirit::Id coverage = ConstU32(1u);
                if (samples > 1) {
                    const Sirit::Id mask_type =
                        module_.TypeArray(T(Basic::U32), ConstU32(1u));
                    const Sirit::Id var =
                        FragmentBuiltin(spv::BuiltIn::SampleMask, mask_type);
                    const Sirit::Id pointer = module_.OpAccessChain(
                        Ptr(spv::StorageClass::Input, T(Basic::U32)), var, ConstU32(0u));
                    coverage = module_.OpBitwiseAnd(
                        T(Basic::U32), module_.OpLoad(T(Basic::U32), pointer),
                        ConstU32((1u << samples) - 1u));
                }
                const Sirit::Id helper = module_.OpLoad(
                    T(Basic::Bool),
                    FragmentBuiltin(spv::BuiltIn::HelperInvocation, T(Basic::Bool)));
                return module_.OpSelect(T(Basic::U32), helper, ConstU32(0u), coverage);
            });
        value.value != 0) {
        return value;
    }
    return Undef(u32_type);
}


Sirit::Id Builder::GlInVar() {
    if (gl_in_var_.value != 0) {
        return gl_in_var_;
    }
    // The previous stage hands the geometry program its vertices as the per-vertex block, not as
    // a bare vec4: Vulkan's gl_in is an array of gl_PerVertex, so the built-in position lives in
    // a struct member (the old backend declares the same block,
    // backend/spirv/spirv_emit_context.cpp).
    const Sirit::Id vec4 = Vec(T(Basic::F32), 4);
    const Sirit::Id per_vertex = module_.TypeStruct(std::span<const Sirit::Id>(&vec4, 1));
    module_.Name(per_vertex, "gl_PerVertex");
    module_.MemberDecorate(per_vertex, 0, spv::Decoration::BuiltIn,
                           static_cast<u32>(spv::BuiltIn::Position));
    const Sirit::Id array = module_.TypeArray(per_vertex, ConstU32(geometry_->input_vertices));
    gl_in_var_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, array),
                                          spv::StorageClass::Input);
    module_.Name(gl_in_var_, "gl_in");
    AddInterface(gl_in_var_);
    return gl_in_var_;
}

Sirit::Id Builder::GeometryInputVar(u32 location) {
    if (const auto it = geometry_inputs_.find(location); it != geometry_inputs_.end()) {
        return it->second;
    }
    // One array element per input vertex, one vec4 per parameter, at the location the export
    // stage wrote it to (its output offset / 16 - 1).
    const Sirit::Id type =
        module_.TypeArray(Vec(T(Basic::F32), 4), ConstU32(geometry_->input_vertices));
    const Sirit::Id var =
        module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, type), spv::StorageClass::Input);
    module_.Name(var, "gs_in_param_" + std::to_string(location));
    module_.Decorate(var, spv::Decoration::Location, location);
    geometry_inputs_.emplace(location, var);
    AddInterface(var);
    return var;
}

Sirit::Id Builder::GeometryInputComponent(u32 location, Sirit::Id vertex, u32 component) {
    // The geometry program's ES-ring reads name a component of an input parameter; the ring
    // address's per-vertex part is Vulkan's array index.
    const Sirit::Id array = GeometryInputVar(location);
    const Sirit::Id element = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, Vec(T(Basic::F32), 4)), array, vertex);
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, T(Basic::F32)), element, ConstU32(component));
    return NoteType(module_.OpBitcast(T(Basic::U32), module_.OpLoad(T(Basic::F32), pointer)),
                    T(Basic::U32));
}

Sirit::Id Builder::GeometryPosition(Sirit::Id vertex, u32 component) {
    const Sirit::Id array = GlInVar();
    const Sirit::Id element = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, Vec(T(Basic::F32), 4)), array, vertex, ConstU32(0));
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, T(Basic::F32)), element, ConstU32(component));
    return NoteType(module_.OpBitcast(T(Basic::U32), module_.OpLoad(T(Basic::F32), pointer)),
                    T(Basic::U32));
}

Sirit::Id Builder::VertexOutput(u32 location) {
    return VertexOutputAt(location, vertex_ != nullptr && vertex_->clip_distance_emulation);
}

Sirit::Id Builder::VertexOutputAt(u32 location, bool shift) {
    // The emulated clip distance takes Location 0 (the old backend's cldist_attr0), so a game
    // parameter is declared one location past its slot. The caller decides: the motion varyings
    // keep their fixed locations so the fragment stage's matching inputs stay where they are.
    const u32 declared = location + (shift ? 1u : 0u);
    if (declared >= 32) {
        // The emulated clip distance takes Location 0; a game output at 31 cannot move to 32.
        Fail("vertex_output_location", std::to_string(location));
        return Sirit::Id{};
    }
    if (const auto it = vertex_outputs_.find(declared); it != vertex_outputs_.end()) {
        return it->second;
    }
    if (table_draw_id_ && declared == ::Shader::AbiV2::TableRowLocation) {
        // A game export at the row location: the same refusal as the fragment input's.
        Fail("table_row_location", std::to_string(declared));
        return Sirit::Id{};
    }
    const Sirit::Id type = Vec(T(Basic::F32), 4);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(var, "param_out_" + std::to_string(declared));
    module_.Decorate(var, spv::Decoration::Location, declared);
    vertex_outputs_.emplace(declared, var);
    AddInterface(var);
    return var;
}

Sirit::Id Builder::MrtOutput(u32 target) {
    if (const auto it = mrt_outputs_.find(target); it != mrt_outputs_.end()) {
        return it->second;
    }
    const Sirit::Id type = Vec(T(Basic::F32), 4);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, type);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(var, "mrt_" + std::to_string(target));
    if (fragment_ != nullptr && fragment_->dual_source_blending && target < 2) {
        // Both sources of a dual-source draw are output 0's two indices (the old backend's
        // DefineOutputs: Location 0 and Decoration::Index target).
        module_.Decorate(var, spv::Decoration::Location, 0u);
        module_.Decorate(var, spv::Decoration::Index, target);
    } else {
        module_.Decorate(var, spv::Decoration::Location, target);
    }
    mrt_outputs_.emplace(target, var);
    AddInterface(var);
    return var;
}

Sirit::Id Builder::PositionOutput() {
    if (position_output_.value != 0) {
        return position_output_;
    }
    const Sirit::Id type = Vec(T(Basic::F32), 4);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, type);
    position_output_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(position_output_, "gl_Position");
    module_.Decorate(position_output_, spv::Decoration::BuiltIn, spv::BuiltIn::Position);
    AddInterface(position_output_);
    return position_output_;
}

Sirit::Id Builder::DepthOutput() {
    if (depth_output_.value != 0) {
        return depth_output_;
    }
    const Sirit::Id type = T(Basic::F32);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, type);
    depth_output_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(depth_output_, "gl_FragDepth");
    module_.Decorate(depth_output_, spv::Decoration::BuiltIn, spv::BuiltIn::FragDepth);
    AddInterface(depth_output_);
    writes_depth_ = true;
    return depth_output_;
}

Sirit::Id Builder::PointSizeOutput() {
    if (point_size_output_.value != 0) {
        return point_size_output_;
    }
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, T(Basic::F32));
    point_size_output_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(point_size_output_, "gl_PointSize");
    module_.Decorate(point_size_output_, spv::Decoration::BuiltIn, spv::BuiltIn::PointSize);
    AddInterface(point_size_output_);
    return point_size_output_;
}

Sirit::Id Builder::LayerOutput() {
    if (layer_output_.value != 0) {
        return layer_output_;
    }
    // ShaderLayer/ShaderViewportIndex are SPIR-V 1.5; a 1.3 module for Vulkan 1.1 uses the
    // extension capability instead.
    module_.AddExtension("SPV_EXT_shader_viewport_index_layer");
    module_.AddCapability(spv::Capability::ShaderViewportIndexLayerEXT);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, T(Basic::U32));
    layer_output_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(layer_output_, "gl_Layer");
    module_.Decorate(layer_output_, spv::Decoration::BuiltIn, spv::BuiltIn::Layer);
    AddInterface(layer_output_);
    return layer_output_;
}

Sirit::Id Builder::ViewportIndexOutput() {
    if (viewport_index_output_.value != 0) {
        return viewport_index_output_;
    }
    module_.AddExtension("SPV_EXT_shader_viewport_index_layer");
    module_.AddCapability(spv::Capability::ShaderViewportIndexLayerEXT);
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, T(Basic::U32));
    viewport_index_output_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Output);
    module_.Name(viewport_index_output_, "gl_ViewportIndex");
    module_.Decorate(viewport_index_output_, spv::Decoration::BuiltIn,
                     spv::BuiltIn::ViewportIndex);
    AddInterface(viewport_index_output_);
    return viewport_index_output_;
}

Sirit::Id Builder::DistanceOutput(bool cull) {
    Sirit::Id& output = cull ? cull_distance_output_ : clip_distance_output_;
    if (output.value != 0) {
        return output;
    }
    if (!cull && vertex_ != nullptr && vertex_->clip_distance_emulation) {
        // A host without clip distances takes the four emulated ones as one varying at
        // Location 0, as the old backend's cldist_attr0 does: the built-in has no support on
        // such a driver, and the fragment stage reads the varying and demotes there
        // (EmitFragmentClipDistances). Every other vertex output is one location past its slot
        // (VertexOutput). The zero initializer makes a distance the shader does not write read
        // zero ("not outside") instead of undefined.
        const Sirit::Id type = Vec(T(Basic::F32), 4);
        std::array<Sirit::Id, EmulatedClipDistanceCount> zeros;
        zeros.fill(ConstF32(0.0f));
        output = module_.AddGlobalVariable(Ptr(spv::StorageClass::Output, type),
                                          spv::StorageClass::Output,
                                          module_.ConstantComposite(type, zeros));
        module_.Name(output, "cldist_attr0");
        module_.Decorate(output, spv::Decoration::Location, 0u);
        AddInterface(output);
        return output;
    }
    module_.AddCapability(cull ? spv::Capability::CullDistance : spv::Capability::ClipDistance);
    const Sirit::Id type = module_.TypeArray(T(Basic::F32), ConstU32(MaxDistanceOutputs));
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, type);
    std::array<Sirit::Id, MaxDistanceOutputs> zeros;
    zeros.fill(ConstF32(0.0f));
    const Sirit::Id initializer = module_.ConstantComposite(type, zeros);
    output = module_.AddGlobalVariable(pointer, spv::StorageClass::Output, initializer);
    module_.Name(output, cull ? "gl_CullDistance" : "gl_ClipDistance");
    module_.Decorate(output, spv::Decoration::BuiltIn,
                     cull ? spv::BuiltIn::CullDistance : spv::BuiltIn::ClipDistance);
    AddInterface(output);
    return output;
}

void Builder::WriteComponent(Sirit::Id var, u32 component, Sirit::Id value) {
    const Sirit::Id pointer_type = Ptr(spv::StorageClass::Output, T(Basic::F32));
    const Sirit::Id pointer =
        module_.OpAccessChain(pointer_type, var, ConstU32(component));
    module_.OpStore(pointer, AsF32(value));
}

void Builder::WriteScalar(Sirit::Id var, Sirit::Id value) {
    module_.OpStore(var, AsF32(value));
}

void Builder::WriteIntScalar(Sirit::Id var, Sirit::Id value) {
    // The GCN export is a float-typed dword; gl_Layer/gl_ViewportIndex are integers.
    module_.OpStore(var, module_.OpBitcast(T(Basic::U32), AsF32(value)));
}

void Builder::WriteDistance(Sirit::Id var, u32 index, Sirit::Id value) {
    const Sirit::Id pointer = Ptr(spv::StorageClass::Output, T(Basic::F32));
    module_.OpStore(module_.OpAccessChain(pointer, var, ConstU32(index)), AsF32(value));
}

void Builder::AddInterface(Sirit::Id var) {
    for (const Sirit::Id existing : interfaces_) {
        if (existing.value == var.value) {
            return;
        }
    }
    interfaces_.push_back(var);
}

Sirit::Id Builder::SubgroupLane() {
    if (SplitComputeWave()) {
        return NoteType(module_.OpBitwiseAnd(T(Basic::U32), LocalLinearId(), ConstU32(63)),
                        T(Basic::U32));
    }
    if (subgroup_lane_var_.value == 0) {
        module_.AddCapability(spv::Capability::GroupNonUniform);
        const Sirit::Id pointer = Ptr(spv::StorageClass::Input, T(Basic::U32));
        subgroup_lane_var_ = module_.AddGlobalVariable(pointer, spv::StorageClass::Input);
        module_.Name(subgroup_lane_var_, "subgroup_lane");
        module_.Decorate(subgroup_lane_var_, spv::Decoration::BuiltIn,
                         spv::BuiltIn::SubgroupLocalInvocationId);
        if (stage_ == Stage::Fragment) {
            // Integer fragment inputs need Flat; the decoration is invalid on a vertex input.
            module_.Decorate(subgroup_lane_var_, spv::Decoration::Flat);
        }
        AddInterface(subgroup_lane_var_);
    }
    if (lane_load_.value != 0 && lane_load_epoch_ == label_epoch_) {
        // The builtin is invariant per invocation; the lane tests of one label share a load.
        return lane_load_;
    }
    const Sirit::Id load = NoteType(module_.OpLoad(T(Basic::U32), subgroup_lane_var_),
                                    T(Basic::U32));
    lane_load_ = load;
    lane_load_epoch_ = label_epoch_;
    return load;
}

Sirit::Id Builder::ComputeBuiltin(spv::BuiltIn builtin, u32 component) {
    const u32 key = u32(builtin);
    Sirit::Id var{};
    if (const auto it = compute_inputs_.find(key); it != compute_inputs_.end()) {
        var = it->second;
    } else {
        const Sirit::Id type = Vec(T(Basic::U32), 3);
        const Sirit::Id pointer = Ptr(spv::StorageClass::Input, type);
        var = module_.AddGlobalVariable(pointer, spv::StorageClass::Input);
        module_.Name(var, builtin == spv::BuiltIn::WorkgroupId ? "workgroup_id"
                                                              : "local_invocation_id");
        module_.Decorate(var, spv::Decoration::BuiltIn, builtin);
        AddInterface(var);
        compute_inputs_.emplace(key, var);
    }
    return module_.OpCompositeExtract(T(Basic::U32), module_.OpLoad(Vec(T(Basic::U32), 3), var),
                                      component);
}

Sirit::Id Builder::VertexAttributeVar(const VertexInputAttribute& attribute) {
    if (const auto it = vertex_attribute_vars_.find(attribute.location);
        it != vertex_attribute_vars_.end()) {
        return it->second;
    }
    const Sirit::Id component =
        Gcn::GetNumberClass(attribute.number_format) == Gcn::NumberClass::Sint ? T(Basic::I32)
        : Gcn::GetNumberClass(attribute.number_format) == Gcn::NumberClass::Uint
            ? T(Basic::U32)
            : T(Basic::F32);
    const Sirit::Id type = Vec(component, 4);
    const Sirit::Id var =
        module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, type), spv::StorageClass::Input);
    module_.Name(var, "vs_in_attr" + std::to_string(attribute.location));
    module_.Decorate(var, spv::Decoration::Location, attribute.location);
    vertex_attribute_vars_.emplace(attribute.location, var);
    AddInterface(var);
    return var;
}

Sirit::Id Builder::VertexAttributeComponent(const VertexInputAttribute& attribute, u32 component) {
    const Sirit::Id var = VertexAttributeVar(attribute);
    const Sirit::Id component_type =
        Gcn::GetNumberClass(attribute.number_format) == Gcn::NumberClass::Sint ? T(Basic::I32)
        : Gcn::GetNumberClass(attribute.number_format) == Gcn::NumberClass::Uint
            ? T(Basic::U32)
            : T(Basic::F32);
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::Input, component_type), var, ConstU32(component));
    const Sirit::Id loaded = NoteType(module_.OpLoad(component_type, pointer), component_type);
    // The fetch shader converts the loaded value to float (the number conversion) before the
    // swizzle, exactly as EmitFetch (translate.cpp) does for every component.
    return ReadComponentConversion(loaded, attribute.number_conversion);
}

Sirit::Id Builder::VertexBuiltin(spv::BuiltIn builtin) {
    const u32 key = u32(builtin);
    Sirit::Id& var = vertex_builtin_vars_[key];
    if (var.value == 0) {
        if (builtin == spv::BuiltIn::BaseVertex || builtin == spv::BuiltIn::BaseInstance ||
            builtin == spv::BuiltIn::DrawIndex) {
            // Only a module that reads a draw parameter declares the capability: a device
            // without shaderDrawParameters (the feature is requested, not required) could not
            // create the pipeline of any vertex module otherwise, and a program that does not
            // use the builtin does not need it. The old backend declares it per load too.
            // DrawIndex is core in SPIR-V 1.3 (this module's version); the other two are not.
            if (builtin != spv::BuiltIn::DrawIndex) {
                module_.AddExtension("SPV_KHR_shader_draw_parameters");
            }
            module_.AddCapability(spv::Capability::DrawParameters);
        }
        var = module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, T(Basic::U32)),
                                        spv::StorageClass::Input);
        if (builtin == spv::BuiltIn::VertexIndex) {
            module_.Name(var, "gl_VertexIndex");
        } else if (builtin == spv::BuiltIn::InstanceIndex) {
            module_.Name(var, "gl_InstanceIndex");
        } else if (builtin == spv::BuiltIn::BaseVertex) {
            module_.Name(var, "gl_BaseVertex");
        } else if (builtin == spv::BuiltIn::DrawIndex) {
            module_.Name(var, "gl_DrawID");
        } else {
            module_.Name(var, "gl_BaseInstance");
        }
        module_.Decorate(var, spv::Decoration::BuiltIn, builtin);
        AddInterface(var);
    }
    return module_.OpLoad(T(Basic::U32), var);
}

Sirit::Id Builder::PushData() {
    if (ready_ != nullptr) {
        return ReadyPush();
    }
    if (push_data_var_.value == 0) {
        const Sirit::Id f32_type = T(Basic::F32);
        const Sirit::Id u32_type = T(Basic::U32);
        // The runtime's Shader::PushData: the viewport's offset and scale first, then the user
        // data registers the stage reads (bytes 16..79, the packed slots the old backend's
        // PushUd fills), the buffer offsets (byte 80: Shader::NUM_BUFFERS bytes, read as the ten
        // dwords they are), then motion_param at byte 120 and the reduced scene size at byte 124
        // (the fragment prologue's FragCoord scaling). A mod injection appends its block at
        // byte 128 (Shader::AbiV2::ModPushData): SPIR-V allows one PushConstant variable per
        // entry point, so it is the same struct, not a second block.
        // Members are in offset order: a Block's offsets must increase.
        const Sirit::Id ud_regs = module_.TypeArray(u32_type, ConstU32(::Shader::NUM_USER_DATA_REGS));
        const Sirit::Id offsets = module_.TypeArray(u32_type, ConstU32(BufferOffsetDwords));
        // An array inside a Block needs an explicit layout element width for validation.
        module_.Decorate(ud_regs, spv::Decoration::ArrayStride, 4u);
        module_.Decorate(offsets, spv::Decoration::ArrayStride, 4u);
        const bool injected = injection_ != nullptr && injection_->valid;
        const bool bindless = bindless_ != nullptr;
        const Sirit::Id vec4 = Vec(f32_type, 4);
        // The array lengths are the ABI capacities, not the plan's counts: the host writes one
        // BindlessPushData block whose two arrays sit at fixed offsets whatever the program uses.
        const Sirit::Id bindless_images =
            bindless ? module_.TypeArray(u32_type,
                                         ConstU32(::Shader::AbiV2::BindlessMaxStageImages))
                     : Sirit::Id{};
        const Sirit::Id bindless_samplers =
            bindless ? module_.TypeArray(u32_type,
                                         ConstU32(::Shader::AbiV2::BindlessMaxStageSamplers))
                     : Sirit::Id{};
        if (bindless) {
            module_.Decorate(bindless_images, spv::Decoration::ArrayStride, 4u);
            module_.Decorate(bindless_samplers, spv::Decoration::ArrayStride, 4u);
        }
        if (table_) {
            // BB_V2_TABLE: the block carries the row index; the rest of the PushData bytes the
            // shader used to read are in the row. The bindless indices keep their ABI offsets
            // so one pipeline can still push them for a fragment stage with images.
            std::array<Sirit::Id, 3> table_members{u32_type, bindless_images, bindless_samplers};
            const Sirit::Id block = module_.TypeStruct(std::span<const Sirit::Id>{
                table_members.data(), bindless ? 3u : 1u});
            module_.Decorate(block, spv::Decoration::Block);
            module_.Name(block, "PushData");
            module_.MemberDecorate(block, 0, spv::Decoration::Offset, 0u);
            if (bindless) {
                module_.MemberDecorate(block, 1, spv::Decoration::Offset,
                                       ::Shader::AbiV2::BindlessPushOffset);
                module_.MemberDecorate(block, 2, spv::Decoration::Offset,
                                       ::Shader::AbiV2::BindlessSamplerOffset);
            }
            push_data_var_ = module_.AddGlobalVariable(
                Ptr(spv::StorageClass::PushConstant, block), spv::StorageClass::PushConstant);
            module_.Name(push_data_var_, "push_data");
            return push_data_var_;
        }
        std::array<Sirit::Id, 10 + Shader::AbiV2::ModParamVectors + 1> members{
            f32_type, f32_type, f32_type, f32_type, ud_regs,
            offsets,  u32_type, u32_type};
        u32 member = 8;
        if (bindless) {
            members[member++] = bindless_images;
            members[member++] = bindless_samplers;
        }
        const u32 bindless_members = member - 8;
        if (injected) {
            for (u32 i = 0; i < Shader::AbiV2::ModParamVectors + 1; ++i) {
                members[member++] = vec4;
            }
        }
        const u32 member_count = member;
        const Sirit::Id block =
            module_.TypeStruct(std::span<const Sirit::Id>{members.data(), member_count});
        module_.Decorate(block, spv::Decoration::Block);
        module_.Name(block, "PushData");
        for (u32 i = 0; i < 4; ++i) {
            module_.MemberDecorate(block, i, spv::Decoration::Offset, 4u * i);
        }
        module_.MemberDecorate(block, 4, spv::Decoration::Offset, 16u);
        module_.MemberDecorate(block, 5, spv::Decoration::Offset, 80u);
        module_.MemberDecorate(block, 6, spv::Decoration::Offset, 120u);
        module_.MemberDecorate(block, 7, spv::Decoration::Offset, 124u);
        if (bindless) {
            module_.MemberDecorate(block, 8, spv::Decoration::Offset,
                                   ::Shader::AbiV2::BindlessPushOffset);
            module_.MemberDecorate(block, 9, spv::Decoration::Offset,
                                   ::Shader::AbiV2::BindlessSamplerOffset);
        }
        if (injected) {
            for (u32 i = 0; i < Shader::AbiV2::ModParamVectors + 1; ++i) {
                module_.MemberDecorate(block, 8 + bindless_members + i,
                                       spv::Decoration::Offset,
                                       Shader::AbiV2::ModPushOffset + 16u * i);
            }
        }
        push_data_var_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::PushConstant, block),
                                                   spv::StorageClass::PushConstant);
        module_.Name(push_data_var_, "push_data");
        // Not in the entry point's interface: the module is SPIR-V 1.3, where only Input and
        // Output variables are listed (the old backend's 1.6 module lists this one).
    }
    return push_data_var_;
}

Sirit::Id Builder::TableVar() {
    if (table_var_.value != 0) {
        return table_var_;
    }
    // One runtime array of dwords: a row is AbiV2::TableRowDwords of them, so the shader's
    // index is `row * TableRowDwords + word` and the row stride needs no struct type. The plain
    // buffer block has the same layout and is decorated once already; Sirit's declaration cache
    // would hand an identical second struct the same id, so a second Block decoration is not
    // allowed.
    const Sirit::Id block = BufferStruct();
    table_var_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::StorageBuffer, block),
                                           spv::StorageClass::StorageBuffer);
    module_.Name(table_var_, "draw_table");
    module_.Decorate(table_var_, spv::Decoration::DescriptorSet, ::Shader::AbiV2::TableSet);
    module_.Decorate(table_var_, spv::Decoration::Binding, ::Shader::AbiV2::TableBinding);
    return table_var_;
}

Sirit::Id Builder::TableRowIndex() {
    if (table_draw_id_) {
        if (table_row_.value != 0) {
            return table_row_;
        }
        if (stage_ == Stage::Vertex) {
            // The push constant is the first row of the multi-draw series; gl_DrawID is the
            // draw's position in it (0 for a single draw, so the value is the pushed one).
            const Sirit::Id pointer = module_.OpAccessChain(
                Ptr(spv::StorageClass::PushConstant, T(Basic::U32)), PushData(), ConstU32(0u));
            const Sirit::Id base = module_.OpLoad(T(Basic::U32), pointer);
            table_row_ = module_.OpIAdd(T(Basic::U32), base,
                                        VertexBuiltin(spv::BuiltIn::DrawIndex));
        } else {
            // No DrawIndex in the fragment stage: the vertex module wrote the row to a flat
            // varying (TableRowOutput), and this module's pair is the one that generated it.
            table_row_ = TableRowInput();
        }
        return table_row_;
    }
    if (table_push_.value != 0) {
        return table_push_;
    }
    const Sirit::Id pointer = module_.OpAccessChain(Ptr(spv::StorageClass::PushConstant,
                                                        T(Basic::U32)),
                                                    PushData(), ConstU32(0u));
    table_push_ = module_.OpLoad(T(Basic::U32), pointer);
    return table_push_;
}

Sirit::Id Builder::TableRowOutput() {
    if (table_row_io_.value != 0) {
        return table_row_io_;
    }
    const Sirit::Id type = T(Basic::U32);
    const Sirit::Id var =
        module_.AddGlobalVariable(Ptr(spv::StorageClass::Output, type), spv::StorageClass::Output);
    module_.Name(var, "table_row_out");
    module_.Decorate(var, spv::Decoration::Location, ::Shader::AbiV2::TableRowLocation);
    // Same value for every vertex of the draw; the fragment input is flat, and the interface
    // decorations match it.
    module_.Decorate(var, spv::Decoration::Flat);
    table_row_io_ = var;
    AddInterface(var);
    return var;
}

Sirit::Id Builder::TableRowInput() {
    if (table_row_io_.value != 0) {
        return table_row_io_;
    }
    const Sirit::Id type = T(Basic::U32);
    const Sirit::Id var =
        module_.AddGlobalVariable(Ptr(spv::StorageClass::Input, type), spv::StorageClass::Input);
    module_.Name(var, "table_row_in");
    module_.Decorate(var, spv::Decoration::Location, ::Shader::AbiV2::TableRowLocation);
    // An integer fragment input must be flat; the vertex stage writes the same value for all
    // vertices of a draw (a builtin).
    module_.Decorate(var, spv::Decoration::Flat);
    table_row_io_ = var;
    AddInterface(var);
    return module_.OpLoad(type, var);
}

Sirit::Id Builder::TableWord(u32 word) {
    const Sirit::Id row = TableRowIndex();
    const Sirit::Id index = module_.OpIAdd(
        T(Basic::U32), module_.OpIMul(T(Basic::U32), row,
                                      ConstU32(::Shader::AbiV2::TableRowDwords)),
        ConstU32(word));
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), TableVar(), ConstU32(0u), index);
    return module_.OpLoad(T(Basic::U32), pointer);
}

Sirit::Id Builder::TableLoadU64(u32 word) {
    const Sirit::Id low = module_.OpUConvert(T(Basic::U64), TableWord(word));
    const Sirit::Id high = module_.OpShiftLeftLogical(
        T(Basic::U64), module_.OpUConvert(T(Basic::U64), TableWord(word + 1u)), ConstU64(32u));
    return module_.OpBitwiseOr(T(Basic::U64), low, high);
}

Sirit::Id Builder::ViewportPushValue(u32 index) {
    if (ready_ != nullptr) {
        return module_.OpBitcast(T(Basic::F32), ReadyPushWord(2u + index));
    }
    if (table_) {
        return module_.OpBitcast(T(Basic::F32), TableWord(index));
    }
    const Sirit::Id pointer = module_.OpAccessChain(Ptr(spv::StorageClass::PushConstant,
                                                        T(Basic::F32)),
                                                    PushData(), ConstU32(index));
    return module_.OpLoad(T(Basic::F32), pointer);
}

Sirit::Id Builder::MotionParam() {
    if (ready_ != nullptr) {
        return ReadyPushWord(6u);
    }
    if (table_) {
        return TableWord(30u);
    }
    const Sirit::Id pointer = module_.OpAccessChain(Ptr(spv::StorageClass::PushConstant,
                                                        T(Basic::U32)),
                                                    PushData(), ConstU32(6));
    return module_.OpLoad(T(Basic::U32), pointer);
}

Sirit::Id Builder::BufferOffset(u32 slot) {
    // Shader::PushData::buf_offsets[ordinal]: the bytes below the storage alignment the
    // descriptor could not express (the binder binds aligned down, the old backend adds the rest
    // here too). The index is the buffer's dense ordinal among the plan's Buffer resources, not
    // its plan slot (images and samplers advance the slot past NUM_BUFFERS); the binder writes
    // the same byte (DescriptorBinding::offset_index). The member is ten dwords; four byte
    // offsets share one, so take the dword and shift. A vertex stage uses its own half of the
    // array, like the old backend's vertex slots.
    const u32 index =
        ::Shader::AbiV2::BufferOffsetIndex(binding_slot_, BufferOrdinal(slot));
    Sirit::Id loaded{};
    if (table_) {
        // The row carries the same 40 bytes; only the first ten dwords were ever written.
        loaded = TableWord(5u + index / 4u);
    } else {
        const Sirit::Id word = module_.OpAccessChain(Ptr(spv::StorageClass::PushConstant,
                                                         T(Basic::U32)),
                                                     PushData(), ConstU32(5u),
                                                     ConstU32(index / 4u));
        loaded = module_.OpLoad(T(Basic::U32), word);
    }
    const Sirit::Id shift = ConstU32((index % 4u) * 8u);
    return module_.OpBitFieldUExtract(T(Basic::U32), loaded, shift, ConstU32(8u));
}

void Builder::EmitUiEdgeStretch() {
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id u32 = T(Basic::U32);
    const Sirit::Id b1 = T(Basic::Bool);
    const Sirit::Id param = MotionParam();
    const Sirit::Id zero = ConstU32(0);
    const Sirit::Id on = module_.OpINotEqual(b1, param, zero);
    // The edges the game's screen has in the output, normalized: x in the high 16 bits, y in
    // bits 1..15; bit 0 says clip-space +y is the bottom.
    const Sirit::Id ex = module_.OpFMul(
        f32, module_.OpConvertUToF(f32, module_.OpShiftRightLogical(u32, param, ConstU32(16u))),
        ConstF32(1.0f / 65535.0f));
    const Sirit::Id ey = module_.OpFMul(
        f32,
        module_.OpConvertUToF(
            f32, module_.OpShiftRightLogical(
                     u32, module_.OpBitwiseAnd(u32, param, ConstU32(65534u)), ConstU32(1u))),
        ConstF32(1.0f / 32767.0f));
    const Sirit::Id y_down =
        module_.OpINotEqual(b1, module_.OpBitwiseAnd(u32, param, ConstU32(1u)), zero);
    const Sirit::Id vec4 = Vec(f32, 4);
    const Sirit::Id position = module_.OpLoad(vec4, PositionOutput());
    const Sirit::Id x = module_.OpCompositeExtract(f32, position, 0u);
    const Sirit::Id y = module_.OpCompositeExtract(f32, position, 1u);
    const Sirit::Id w = module_.OpFAbs(f32, module_.OpCompositeExtract(f32, position, 3u));
    // On the edge (within 0.002: a pixel of the 1080 lines, two of the 1920 columns) or past it.
    const auto out = [&](Sirit::Id v, Sirit::Id edge) {
        return module_.OpFOrdGreaterThanEqual(
            b1, module_.OpFAbs(f32, v),
            module_.OpFMul(f32, w, module_.OpFSub(f32, edge, ConstF32(0.002f))));
    };
    // On the edge only (up to two pixels past it: Scaleform's anti-aliasing fringe).
    const auto at = [&](Sirit::Id v, Sirit::Id edge) {
        return module_.OpLogicalAnd(
            b1, out(v, edge),
            module_.OpFOrdLessThanEqual(
                b1, module_.OpFAbs(f32, v),
                module_.OpFMul(f32, w, module_.OpFAdd(f32, edge, ConstF32(0.004f)))));
    };
    const Sirit::Id towards_bottom =
        module_.OpSelect(f32, y_down, y, module_.OpFNegate(f32, y));
    const Sirit::Id lower = module_.OpFOrdGreaterThan(
        b1, towards_bottom, module_.OpFMul(f32, w, ConstF32(0.4f)));
    const Sirit::Id corner = module_.OpLogicalAnd(b1, out(x, ex), out(y, ey));
    const Sirit::Id snap_x = module_.OpLogicalAnd(
        b1, on, module_.OpLogicalOr(b1, corner, module_.OpLogicalAnd(b1, lower, at(x, ex))));
    const Sirit::Id snap_y = module_.OpLogicalAnd(b1, on, corner);
    // v * |w| / |v|: the output's edge on v's side.
    const auto snap = [&](Sirit::Id v, Sirit::Id when) {
        return module_.OpSelect(
            f32, when,
            module_.OpFDiv(f32, module_.OpFMul(f32, v, w), module_.OpFAbs(f32, v)), v);
    };
    module_.OpStore(PositionOutput(), module_.OpCompositeInsert(
                                          vec4, snap(y, snap_y),
                                          module_.OpCompositeInsert(vec4, snap(x, snap_x),
                                                                    position, 0u),
                                          1u));
}

bool Builder::EmitVertexEpilogue() {
    if (stage_ != Stage::Vertex || vertex_ == nullptr) {
        return true;
    }
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id vec4 = Vec(f32, 4);
    // The old frontend's LowerUserClipPlanes writes dot(position, plane) from the last position
    // export, before the epilogue rewrites it, and only when no EXP carries the shader's own
    // distances (both share the eight slots). The map the EXP writes are decoded with is the
    // draw's (`exports_`); the stage info's copy is the same map in production.
    if (vertex_->user_clip_plane_mask != 0) {
        const VertexExportMap& map = exports_ != nullptr ? *exports_ : vertex_->exports;
        bool exports_distances = false;
        for (const auto& position : map.position) {
            for (const auto& slot : position) {
                exports_distances |= slot.output == ExportOutput::ClipDistance;
            }
        }
        if (!exports_distances) {
            const Sirit::Id position = module_.OpLoad(vec4, PositionOutput());
            const Sirit::Id clip = DistanceOutput(false);
            const Sirit::Id pointer_type = Ptr(spv::StorageClass::Output, f32);
            for (u32 plane = 0; plane < vertex_->user_clip_planes.size(); ++plane) {
                if (((vertex_->user_clip_plane_mask >> plane) & 1u) == 0) {
                    continue;
                }
                if (vertex_->clip_distance_emulation && plane >= EmulatedClipDistanceCount) {
                    // The emulated varying holds four distances (stage_v2_stage.cpp refuses a
                    // larger mask); writing a fifth would leave the vector.
                    return Fail("clip_plane_index", std::to_string(plane));
                }
                Sirit::Id distance{};
                for (u32 component = 0; component < 4; ++component) {
                    const Sirit::Id value = module_.OpCompositeExtract(f32, position, component);
                    const Sirit::Id coefficient = ConstF32(
                        std::bit_cast<float>(vertex_->user_clip_planes[plane][component]));
                    // The old frontend's first term is a multiply, the rest are FMAs.
                    distance = component == 0
                                   ? module_.OpFMul(f32, value, coefficient)
                                   : module_.OpFma(f32, value, coefficient, distance);
                }
                module_.OpStore(module_.OpAccessChain(pointer_type, clip, ConstU32(plane)),
                                distance);
            }
        }
    }
    // Depth first, then the window-to-clip conversion, as the old backend's EmitEpilogue
    // (emit_spirv_special.cpp): the second pass rewrites x and y only, so the order of the two
    // transforms does not change z, but keeping it identical rules out a difference.
    if (vertex_->depth_negative_one_to_one) {
        const Sirit::Id position = module_.OpLoad(vec4, PositionOutput());
        const Sirit::Id z = module_.OpCompositeExtract(f32, position, 2u);
        const Sirit::Id w = module_.OpCompositeExtract(f32, position, 3u);
        const Sirit::Id depth =
            module_.OpFMul(f32, module_.OpFAdd(f32, z, w), ConstF32(0.5f));
        module_.OpStore(PositionOutput(), module_.OpCompositeInsert(vec4, depth, position, 2u));
    }
    if (vertex_->clip_disabled) {
        const Sirit::Id position = module_.OpLoad(vec4, PositionOutput());
        const Sirit::Id x = module_.OpCompositeExtract(f32, position, 0u);
        const Sirit::Id y = module_.OpCompositeExtract(f32, position, 1u);
        const Sirit::Id z = module_.OpCompositeExtract(f32, position, 2u);
        const Sirit::Id w = module_.OpCompositeExtract(f32, position, 3u);
        const Sirit::Id xoffset = ViewportPushValue(0);
        const Sirit::Id yoffset = ViewportPushValue(1);
        const Sirit::Id xscale = ViewportPushValue(2);
        const Sirit::Id yscale = ViewportPushValue(3);
        // The viewport is the maximum the host allows, the window coordinates the program
        // writes are relative to it (the old frontend reads the same two profile limits).
        const Sirit::Id viewport_w =
            ConstF32(float(std::min<u32>(vertex_->max_viewport_width / 2, 8_KB)));
        const Sirit::Id viewport_h =
            ConstF32(float(std::min<u32>(vertex_->max_viewport_height / 2, 8_KB)));
        const Sirit::Id window_x =
            module_.OpFAdd(f32, module_.OpFMul(f32, x, xscale), xoffset);
        const Sirit::Id ndc_x =
            module_.OpFSub(f32, module_.OpFDiv(f32, window_x, viewport_w), ConstF32(1.0f));
        const Sirit::Id window_y =
            module_.OpFAdd(f32, module_.OpFMul(f32, y, yscale), yoffset);
        const Sirit::Id ndc_y =
            module_.OpFSub(f32, module_.OpFDiv(f32, window_y, viewport_h), ConstF32(1.0f));
        const Sirit::Id converted =
            module_.OpCompositeConstruct(vec4, std::array<Sirit::Id, 4>{ndc_x, ndc_y, z, w});
        module_.OpStore(PositionOutput(), converted);
    } else if (vertex_ != nullptr && !vertex_->motion_vectors) {
        // Any vertex shader can draw the UI; outside it motion_param is 0 and this is a no-op.
        // A motion draw uses the same push slot for its motion parameter (never 0), so the old
        // backend skips the snap for it; otherwise the snap would read the motion index as edges.
        EmitUiEdgeStretch();
    }
    if (injection_ != nullptr && injection_->valid && !EmitInjection()) {
        return false;
    }
    // After the injection: the module stores the final position, so the vectors include a mod's
    // displacement. The previous value is the one this vertex stored last frame, with the
    // injection of that frame, which is what keeps a swaying mod's vectors consistent.
    if (!EmitVertexMotion()) {
        return false;
    }
    return EmitVertexSceneJitter();
}

bool Builder::EmitVertexSceneJitter() {
    if (!scene_jitter_enabled_) {
        return true;
    }
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id vec4 = Vec(f32, 4);
    const Sirit::Id f32_ptr = Ptr(spv::StorageClass::PhysicalStorageBuffer, f32);
    const Sirit::Id jx_ptr =
        module_.OpConvertUToPtr(f32_ptr, ConstU64(vertex_->scene_jitter_address));
    const Sirit::Id jy_ptr =
        module_.OpConvertUToPtr(f32_ptr, ConstU64(vertex_->scene_jitter_address + 4u));
    const Sirit::Id jx = module_.OpLoad(f32, jx_ptr, spv::MemoryAccessMask::Aligned, 4u);
    const Sirit::Id jy = module_.OpLoad(f32, jy_ptr, spv::MemoryAccessMask::Aligned, 4u);
    const Sirit::Id pos = module_.OpLoad(vec4, PositionOutput());
    const Sirit::Id px = module_.OpCompositeExtract(f32, pos, 0u);
    const Sirit::Id py = module_.OpCompositeExtract(f32, pos, 1u);
    const Sirit::Id pw = module_.OpCompositeExtract(f32, pos, 3u);
    const Sirit::Id jx_w = module_.OpFMul(f32, jx, pw);
    const Sirit::Id jy_w = module_.OpFMul(f32, jy, pw);
    const Sirit::Id jpx = module_.OpFAdd(f32, px, jx_w);
    const Sirit::Id jpy = module_.OpFAdd(f32, py, jy_w);
    const Sirit::Id pos1 = module_.OpCompositeInsert(vec4, jpx, pos, 0u);
    const Sirit::Id pos2 = module_.OpCompositeInsert(vec4, jpy, pos1, 1u);
    module_.OpStore(PositionOutput(), pos2);
    return true;
}

} // namespace GcnV2::Spirv
