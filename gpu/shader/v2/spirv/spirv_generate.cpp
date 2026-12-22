// SPDX-FileCopyrightText: Copyright 2026 bbport contributors

// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: module assembly and the supported-subset gate. A program is
// refused before any code is emitted when it needs an instruction, resource form or control-flow
// shape the first slice does not lower; the corpus report counts those reasons.
#include <algorithm>
#include <array>
#include <cstdio>

#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/spirv/spirv_builder.h"
#include "shader/abi_v2/spec_constants.h"
#include "shim/bb_env.h"
#include "shim/bbport_contributors.h"

namespace GcnV2::Spirv {

namespace {

std::string ModifierNames(u32 mods) {
    std::string names;
    const auto add = [&names, mods](GcnV2::MimgModifier modifier, const char* name) {
        if ((mods & (1u << u32(modifier))) == 0) {
            return;
        }
        if (!names.empty()) {
            names += '+';
        }
        names += name;
    };
    add(GcnV2::MimgModifier::Lod, "lod");
    add(GcnV2::MimgModifier::LodBias, "bias");
    add(GcnV2::MimgModifier::LodClamp, "clamp");
    add(GcnV2::MimgModifier::Derivative, "deriv");
    add(GcnV2::MimgModifier::CoarseDerivative, "coarse");
    add(GcnV2::MimgModifier::Level0, "lz");
    add(GcnV2::MimgModifier::Pcf, "pcf");
    add(GcnV2::MimgModifier::Offset, "offset");
    return names;
}

const std::string& MemName(const Ir::Program& program, const Ir::MemInfo& mem) {
    static const std::string unknown = "?";
    return mem.name < program.mem_names.size() ? program.mem_names[mem.name] : unknown;
}

} // namespace

const char* StageName(Stage stage) noexcept {
    switch (stage) {
    case Stage::Vertex:
        return "vs";
    case Stage::Fragment:
        return "ps";
    case Stage::Compute:
        return "cs";
    case Stage::Export:
        return "es";
    case Stage::Local:
        return "ls";
    case Stage::Geometry:
        return "gs";
    case Stage::Hull:
        return "hs";
    case Stage::Domain:
        return "ds";
    }
    return "?";
}

namespace {

/// The stage tag of the OpSource program name. GCN's own names (VS/PS/CS/ES/LS/GS/HS/DS) keep
/// the shader-mod layer's identity obvious and stable across translator revisions.
const char* StageTag(Stage stage) noexcept {
    switch (stage) {
    case Stage::Vertex:
        return "VS";
    case Stage::Fragment:
        return "PS";
    case Stage::Compute:
        return "CS";
    case Stage::Export:
        return "ES";
    case Stage::Local:
        return "LS";
    case Stage::Geometry:
        return "GS";
    case Stage::Hull:
        return "HS";
    case Stage::Domain:
        return "DS";
    }
    return "??";
}

} // namespace

Builder::Builder(const Ir::Program& program, const Cfg::Program& cfg,
                 const Cfg::Dominators& dominators, const Cfg::Tree& tree,
                 const Plan::Plan& plan, Stage stage, u64 program_hash,
                 const VertexExportMap* exports, u32 subgroup_size, const ComputeInfo* compute,
                 const GeometryInfo* geometry, const TessellationInfo* tess,
                 u32 user_data_binding, u32 user_data_mask, bool user_data_vertex,
                 bool buffer_offsets, const VertexStageInfo* vertex,
                 const FragmentStageInfo* fragment, const FloatModes* float_modes,
                 const Inject::Program* injection, const BindlessInfo* bindless, bool table,
                 bool table_draw_id, const ReadyInfo* ready, Plan::VsRole vs_role,
                 const Plan::UpscaleHints* upscale)
    : program_{program}, cfg_{cfg}, dominators_{dominators}, tree_{tree}, plan_{plan},
      stage_{stage}, program_hash_{program_hash}, exports_{exports},
      subgroup_size_{subgroup_size}, compute_{compute}, float_modes_{float_modes},
      geometry_{geometry}, tess_{tess}, vertex_{vertex}, fragment_{fragment},
      injection_{injection}, bindless_{bindless},
      bindless_all_{fragment != nullptr && fragment->bindless_all},
      scene_jitter_enabled_{stage == Stage::Vertex && vertex != nullptr && vertex->scene_jitter &&
                            vertex->scene_jitter_address != 0 && !vertex->clip_disabled &&
                            (vs_role == Plan::VsRole::Scene3D ||
                             vs_role == Plan::VsRole::Skybox)},
      table_{table}, ready_{ready}, upscale_{upscale},
      table_draw_id_{table_draw_id && table}, user_data_binding_{user_data_binding},
      binding_slot_{BindingSlot(stage)}, user_data_mask_{user_data_mask},
      user_data_vertex_{user_data_vertex}, buffer_offsets_{buffer_offsets},
      module_{0x00010300u}, ir_of_cfg_(cfg.blocks.size(), Ir::NoBlock),
      cfg_of_ir_(program.blocks.size(), Cfg::NoBlock), loops_(cfg.blocks.size()),
      controls_(cfg.blocks.size()), merge_owner_(cfg.blocks.size() + 1, Cfg::NoBlock),
      split_merges_(cfg.blocks.size()), split_emitted_(cfg.blocks.size(), 0) {
    for (u32 i = 0; i < program.blocks.size(); ++i) {
        const u32 cfg_block = program.blocks[i].cfg_block;
        cfg_of_ir_[i] = cfg_block;
        if (cfg_block < ir_of_cfg_.size()) {
            ir_of_cfg_[cfg_block] = i;
        }
    }
    values_.assign(program.values.size(), {});
    value_types_.assign(program.values.size(), {});
    value_ready_.assign(program.values.size(), 0);
    block_labels_.resize(program.blocks.size());
    cfg_labels_.assign(cfg.blocks.size(), {});
    image_specs_.assign(plan.resources.size(), nullptr);
    const std::vector<ImageSpecialization>* images =
        vertex_ != nullptr     ? &vertex_->images
        : fragment_ != nullptr ? &fragment_->images
        : compute_ != nullptr  ? &compute_->images
                               : nullptr;
    if (images != nullptr) {
        for (const auto& spec : *images) {
            if (spec.slot < image_specs_.size()) {
                image_specs_[spec.slot] = &spec;
            }
        }
    }
    paged_slots_.assign(plan.resources.size(), 0);
    if (compute_ != nullptr && compute_->paged_buffer_mask != 0) {
        // The mask counts the plan's buffers in plan order (the same order the compute binder
        // resolves them in); the translator needs it per plan slot.
        u32 ordinal = 0;
        for (const Plan::Resource& resource : plan.resources) {
            if (resource.kind != Plan::ResourceKind::Buffer &&
                resource.kind != Plan::ResourceKind::Gds) {
                continue;
            }
            if ((compute_->paged_buffer_mask & (u64{1} << ordinal)) != 0) {
                paged_slots_[resource.slot] = 1;
            }
            ++ordinal;
        }
    }
}

bool Builder::Fail(std::string reason, std::string detail) {
    if (!failed_) {
        reason_ = std::move(reason);
        detail_ = std::move(detail);
        failed_ = true;
    }
    return false;
}

bool Builder::MemorySupported(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const u32 slot = inst.imm < plan_.node_slots.size() ? plan_.node_slots[inst.imm]
                                                        : Plan::NoSlot;
    switch (mem.kind) {
    case Ir::MemKind::CacheOp:
        return true;
    case Ir::MemKind::ScalarLoad:
        if (mem.words == 0) {
            return Fail("memory_kind", "scalar load without a result");
        }
        return true;
    case Ir::MemKind::BufferLoad:
    case Ir::MemKind::BufferStore: {
        if ((mem.flags & (Ir::MemLds | Ir::MemTfe)) != 0) {
            std::string detail;
            if ((mem.flags & Ir::MemLds) != 0) detail = "lds";
            if ((mem.flags & Ir::MemTfe) != 0) detail += " tfe";
            detail += " dfmt=" + std::to_string(mem.dfmt) + " nfmt=" + std::to_string(mem.nfmt);
            return Fail("buffer_form", detail);
        }
        // Typed MTBUF formats come from the instruction; BUFFER_*_FORMAT_* formats come from the
        // V# the draw binds and reach the plan through ResolveBufferFormats. Both lower to the
        // same unpack/pack path, so the gate is the format, not the opcode.
        if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
            // BB_V2_READY_FORMATTED: a BUFFER_LOAD_FORMAT_* read decodes the descriptor's format
            // at run time, so there is no translation-time format to check here. The Ready gate
            // has already refused its writes, stores, atomics and TFE.
            if (ready_ != nullptr && ready_->allow_formatted &&
                (mem.flags & Ir::MemTyped) == 0 && mem.kind == Ir::MemKind::BufferLoad) {
                if (mem.words < 1 || mem.words > 4) {
                    return Fail("buffer_form",
                                "formatted load with " + std::to_string(mem.words) + " words");
                }
                return true;
            }
            Plan::BufferFormat format;
            std::string detail;
            if (!FormatOfMem(inst, mem, format, detail)) {
                return Fail("buffer_form", detail);
            }
            if (!Plan::FormatSupported(format)) {
                detail = "dfmt=" + std::to_string(format.raw_dfmt) + " nfmt=" +
                         std::to_string(format.raw_nfmt) + " is not lowered";
                return Fail("buffer_form", detail);
            }
            return true;
        }
        if (mem.size != 0 && mem.size != 4) {
            // BUFFER_LOAD_UBYTE/SBYTE/USHORT/SSHORT read one byte or halfword and extend it to
            // a dword; BUFFER_STORE_BYTE/SHORT write the same element through a narrowed view.
            if ((mem.kind == Ir::MemKind::BufferLoad || mem.kind == Ir::MemKind::BufferStore) &&
                (mem.size == 1 || mem.size == 2)) {
                return true;
            }
            // DWORDX2/X3/X4 are still whole dwords: the emitter walks mem.words at +4 bytes.
            if (mem.size == 8 || mem.size == 12 || mem.size == 16) {
                return true;
            }
            return Fail("buffer_element", std::to_string(mem.size));
        }
        return true;
    }
    case Ir::MemKind::ImageSample:
    case Ir::MemKind::ImageGather:
    case Ir::MemKind::ImageLoad:
    case Ir::MemKind::ImageStore: {
        const bool fallback = slot == Plan::NoSlot || slot >= plan_.resources.size();
        if (fallback && mem.kind == Ir::MemKind::ImageStore) {
            return Fail("dynamic_resource", "storage image");
        }
        const Plan::Resource* resource = fallback ? nullptr : &plan_.resources[slot];
        if (resource != nullptr) {
            constexpr u32 read_usage =
                Plan::UsageSample | Plan::UsageGather | Plan::UsageLoad;
            if ((resource->usage & Plan::UsageStore) != 0 &&
                (resource->usage & read_usage) != 0) {
                // SPIR-V image types differ for sampled and storage images; one descriptor
                // cannot be declared as both in the same module.
                return Fail("image_usage", "mixed sample/store");
            }
            if (mem.kind == Ir::MemKind::ImageStore) {
                if ((resource->usage & Plan::UsageStore) == 0) {
                    return Fail("image_usage", "store on a sampled image");
                }
            } else if ((resource->usage & Plan::UsageStore) != 0) {
                return Fail("image_usage", "sample/load on a storage image");
            }
        }
        if ((mem.kind == Ir::MemKind::ImageSample || mem.kind == Ir::MemKind::ImageGather) &&
            plan_.node_sampler_slots[inst.imm] == Plan::NoSlot) {
            const Plan::DynamicReason reason =
                inst.imm < plan_.node_sampler_reasons.size()
                    ? plan_.node_sampler_reasons[inst.imm]
                    : Plan::DynamicReason::Missing;
            return Fail("dynamic_resource", std::string("sampler:") +
                                               Plan::DynamicReasonName(reason));
        }
        // Coarse derivatives take the same Grad operands as exact derivatives (SPIR-V cannot
        // express the coarse rate; the v1 frontend lowers _CD through EmitImageGradient too).
        // The GCN LOD clamp `cl` is a *minimum* level (the level may not be finer than cl), so
        // SPIR-V MinLod would express it, but Shader::Profile carries no shaderResourceMinLod
        // and the v1 frontend consumes the VGPR without reading it; lower _CL identically.
        // BB_V2_IMAGE_MODS=0 restores the old refusal of both.
        static const bool image_mods = !bb_env_off("BB_V2_IMAGE_MODS");
        const u32 forbidden =
            image_mods ? 0u
                       : (MimgBit(GcnV2::MimgModifier::CoarseDerivative) |
                          MimgBit(GcnV2::MimgModifier::LodClamp));
        if ((mem.image_mods & forbidden) != 0) {
            return Fail("image_modifier", std::to_string(mem.image_mods) + " " +
                                             ModifierNames(mem.image_mods & forbidden));
        }
        // OpImageGather's Lod/Bias operands need SPV_AMD_texture_gather_bias_lod, which is not
        // declared; an explicit LOD or a bias gather therefore stays refused. _LZ (level zero)
        // is lowered by four explicit-LOD samples, see EmitImage. Plain gather uses implicit
        // LOD and is only valid in a fragment program (checked by the emitter).
        if (mem.kind == Ir::MemKind::ImageGather &&
            (mem.image_mods & (MimgBit(GcnV2::MimgModifier::LodBias) |
                               MimgBit(GcnV2::MimgModifier::Derivative) |
                               MimgBit(GcnV2::MimgModifier::Lod))) != 0) {
            return Fail("image_modifier", "gather with bias/derivatives/LOD " +
                                             ModifierNames(mem.image_mods));
        }
        if (mem.dmask == 0 && mem.kind != Ir::MemKind::ImageStore) {
            return Fail("image_dmask", "empty dmask");
        }
        if (mem.kind == Ir::MemKind::ImageGather && std::popcount(mem.dmask) != 1) {
            return Fail("image_dmask", "gather needs exactly one channel");
        }
        const ImageSpecialization* spec =
            fallback ? nullptr : ImageSpec(resource->slot);
        const bool arrayed = spec != nullptr
                                 ? spec->arrayed
                                 : (mem.flags & Ir::MemDa) != 0 ||
                                       (!fallback && (resource->usage & Plan::UsageArray) != 0);
        if (fallback && arrayed) {
            // The temporary fallback image is a non-arrayed 2D image; a vec3 coordinate
            // would not match its declared type.
            return Fail("dynamic_resource", "arrayed image without a descriptor");
        }
        // OpImageGather's image operand is 2-D (arrayed 2-D for cubes); a 1-D or 3-D image
        // has no gather form in SPIR-V.
        if (mem.kind == Ir::MemKind::ImageGather && spec != nullptr &&
            spec->dim != ImageDim::Dim2D) {
            return Fail("image_dim", "gather on a non-2D image");
        }
        // A compare sample needs a depth image: Vulkan's depth forms are 1-D/2-D (cubes are a
        // 2-D array view), and an integer T# has no compare op at all.
        const bool has_compare =
            (mem.image_mods & MimgBit(GcnV2::MimgModifier::Pcf)) != 0 &&
            (mem.kind == Ir::MemKind::ImageSample || mem.kind == Ir::MemKind::ImageGather);
        if (has_compare && spec != nullptr) {
            if (spec->sample != ImageSampleClass::Float) {
                return Fail("image_format", "compare on an integer image");
            }
            if (spec->dim != ImageDim::Dim2D) {
                return Fail("image_dim", "compare on a non-2D image");
            }
        }
        const u32 coordinates =
            spec != nullptr ? ImageCoordinateCount(spec) : (arrayed ? 3u : 2u);
        const u32 modifier_words = ImageModifierWords(mem.image_mods, spec);
        if (mem.address_words < modifier_words + coordinates) {
            return Fail("image_coordinate", "not enough address words");
        }
        // _LZ has no LOD operand: its level is the constant zero. Only _L carries one, after
        // the coordinates.
        const bool lod_operand = (mem.image_mods & MimgBit(GcnV2::MimgModifier::Lod)) != 0;
        if (lod_operand && mem.address_words < modifier_words + coordinates + 1) {
            return Fail("image_lod", "explicit LOD without an operand");
        }
        if (mem.kind == Ir::MemKind::ImageStore &&
            mem.data_words < u32(std::popcount(mem.dmask))) {
            return Fail("image_store_data", "not enough data words");
        }
        return true;
    }
    case Ir::MemKind::SharedLoad:
    case Ir::MemKind::SharedStore: {
        if (mem.space != Ir::MemSpace::Shared || (mem.flags & Ir::MemGds) != 0) {
            // GDS is a different address space with its own ordering; not this slice.
            return Fail("shared_or_atomic", MemName(program_, mem));
        }
        if (stage_ == Stage::Local && mem.kind == Ir::MemKind::SharedStore) {
            // The local shader's LDS stores are the patch attributes the hull shader reads, not
            // shared memory: Vulkan has no Workgroup storage in a vertex program. Only the
            // whole-dword forms can be attributes; a sub-dword store has no component mapping.
            if (mem.size != 4 && mem.size != 8) {
                return Fail("shared_or_atomic", MemName(program_, mem) + " local store size");
            }
            return true;
        }
        if (stage_ == Stage::Hull || stage_ == Stage::Domain) {
            // The tessellation stages carry the patch through LDS; the emitter maps the
            // accesses onto the arrayed patch interface instead of Workgroup storage.
            if (mem.size != 4 && mem.size != 8) {
                return Fail("tess_size", MemName(program_, mem));
            }
            return true;
        }
        // Vulkan limits Workgroup storage to compute/mesh/task shaders. A vertex or fragment
        // program has no legal LDS lowering: a Workgroup array would be rejected by spirv-val,
        // and Private storage would lose the cross-invocation sharing the hardware provides.
        if (stage_ != Stage::Compute) {
            return Fail("shared_or_atomic", MemName(program_, mem) + " LDS needs compute");
        }
        // The workgroup array is sized from LDS_SIZE; a program that addresses LDS without an
        // allocated window would read outside it, so it is refused rather than given a guess.
        if (compute_ == nullptr || compute_->lds_size == 0) {
            return Fail("lds_size", MemName(program_, mem));
        }
        return true;
    }
    case Ir::MemKind::Swizzle:
        // DS_SWIZZLE_B32 permutes lanes inside a 32-lane group; it touches no shared memory.
        if (program_.Args(inst).empty()) {
            return Fail("swizzle", "missing source operand");
        }
        return true;
    case Ir::MemKind::BufferAtomic: {
        if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted | Ir::MemLds | Ir::MemTfe)) != 0) {
            return Fail("buffer_atomic", MemName(program_, mem) + " form");
        }
        // BUFFER_ATOMIC_*_X2 is a 64-bit atomic: OpAtomic* on u64 needs the Int64Atomics
        // capability and Vulkan's shaderBufferInt64Atomics feature, which this slice does not
        // query. Refuse rather than emit a module that may not be usable on the device.
        if (mem.size == 8) {
            return Fail("buffer_atomic", MemName(program_, mem) + " needs int64 atomics");
        }
        if (mem.size != 4) {
            return Fail("buffer_atomic", MemName(program_, mem) + " form");
        }
        return true;
    }
    case Ir::MemKind::SharedAtomic: {
        if (mem.space != Ir::MemSpace::Shared ||
            (mem.flags & (Ir::MemGds | Ir::MemDual)) != 0) {
            return Fail("shared_atomic", MemName(program_, mem));
        }
        if (stage_ != Stage::Compute) {
            return Fail("shared_atomic", MemName(program_, mem) + " LDS needs compute");
        }
        if (compute_ == nullptr || compute_->lds_size == 0) {
            return Fail("lds_size", MemName(program_, mem));
        }
        if (mem.size == 8) {
            return Fail("shared_atomic", MemName(program_, mem) + " needs int64 atomics");
        }
        if (mem.size != 4) {
            return Fail("shared_atomic", MemName(program_, mem) + " form");
        }
        return true;
    }
    case Ir::MemKind::ImageAtomic: {
        // Image atomics are compute-only in this slice: the texel pointer needs a concrete
        // storage-image format, which the dispatch's T# supplies for compute Plan images.
        if (stage_ != Stage::Compute) {
            return Fail("shared_or_atomic", MemName(program_, mem));
        }
        return true;
    }
    case Ir::MemKind::DataAppend:
    case Ir::MemKind::DataConsume: {
        const std::string_view name = MemName(program_, mem);
        if (subgroup_size_ == 32 && stage_ == Stage::Fragment) {
            return Fail("wave32_fragment_gds", "helper invocation cannot carry the counter update");
        }
        if (name == "DS_ORDERED_COUNT") {
            // The ordered form has stronger ordering than the append counter; lowering it as a
            // plain atomic would lose that guarantee.
            return Fail("gds_counter", "DS_ORDERED_COUNT");
        }
        if (mem.address_arg == Ir::NoArg || mem.exec_arg == Ir::NoArg) {
            return Fail("gds_counter", std::string(name) + " missing address or EXEC");
        }
        const bool fallback = slot == Plan::NoSlot || slot >= plan_.resources.size();
        if (fallback || plan_.resources[slot].kind != Plan::ResourceKind::Gds) {
            return Fail("gds_counter", std::string(name) + " without a GDS slot");
        }
        // The counter update follows the logical wave: native subgroup in graphics,
        // native64 or paired32 in compute.
        if (subgroup_size_ != 32 && subgroup_size_ != 64) {
            return Fail("wave_size", std::string(name));
        }
        return true;
    }
    case Ir::MemKind::ImageQuery: {
        const std::string_view name =
            mem.name < program_.mem_names.size()
                ? std::string_view(program_.mem_names[mem.name])
                : std::string_view("?");
        const bool resinfo = name.starts_with("IMAGE_GET_RESINFO");
        const bool get_lod = name.starts_with("IMAGE_GET_LOD");
        if (!resinfo && !get_lod) {
            return Fail("image_query", std::string(name));
        }
        const bool fallback = slot == Plan::NoSlot || slot >= plan_.resources.size();
        const Plan::Resource* resource = fallback ? nullptr : &plan_.resources[slot];
        const ImageSpecialization* spec =
            fallback ? nullptr : ImageSpec(resource->slot);
        const bool arrayed = spec != nullptr
                                 ? spec->arrayed
                                 : (mem.flags & Ir::MemDa) != 0 ||
                                       (!fallback && (resource->usage & Plan::UsageArray) != 0);
        if (fallback && arrayed) {
            // The temporary fallback image is non-arrayed; the query result arity would differ.
            return Fail("dynamic_resource", "arrayed image without a descriptor");
        }
        if (!fallback && (resource->usage & Plan::UsageStore) != 0 &&
            (resource->usage & (Plan::UsageSample | Plan::UsageGather | Plan::UsageLoad)) ==
                0) {
            // A storage-only T# is declared with Sampled=2; OpImageQuerySizeLod/Levels and
            // OpTypeSampledImage require a sampled image.
            return Fail("image_query", "query on a storage image");
        }
        if (get_lod) {
            // OpImageQueryLod computes the implicit LOD from derivatives and is therefore
            // restricted to the Fragment execution model. A vertex shader that asks for it
            // would otherwise emit an invalid module.
            if (stage_ != Stage::Fragment) {
                return Fail("image_stage", "GET_LOD outside a fragment program");
            }
            if (plan_.node_sampler_slots[inst.imm] == Plan::NoSlot) {
                const Plan::DynamicReason reason =
                    inst.imm < plan_.node_sampler_reasons.size()
                        ? plan_.node_sampler_reasons[inst.imm]
                        : Plan::DynamicReason::Missing;
                return Fail("dynamic_resource", std::string("sampler:") +
                                                   Plan::DynamicReasonName(reason));
            }
            const u32 coordinates =
                spec != nullptr ? ImageCoordinateCount(spec)
                                : ((mem.flags & Ir::MemDa) != 0 ? 3u : 2u);
            if (mem.address_words < coordinates) {
                return Fail("image_coordinate", "not enough address words");
            }
        } else if (mem.address_words < 1) {
            return Fail("image_coordinate", "RESINFO without a LOD word");
        }
        return true;
    }
    case Ir::MemKind::Clock:
        return Fail("clock", "S_MEMTIME is outside the first slice");
    case Ir::MemKind::Export:
        return true;
    case Ir::MemKind::Interp:
        if (stage_ != Stage::Fragment) {
            return Fail("interp_stage", "VINTRP outside a fragment program");
        }
        if (mem.attr >= 32 || mem.chan >= 4) {
            return Fail("interp_attr", std::to_string(mem.attr));
        }
        return true;
    }
    return Fail("memory_kind", Ir::OpName(inst.op));
}

bool Builder::CheckSupported() {
    if (!IsVertexClass(stage_) && stage_ != Stage::Fragment && stage_ != Stage::Compute &&
        stage_ != Stage::Geometry && stage_ != Stage::Hull && stage_ != Stage::Domain) {
        return Fail("stage", StageName(stage_));
    }
    if (stage_ == Stage::Hull || stage_ == Stage::Domain) {
        // The patch layout, the topology and the control-point counts are module content, so a
        // module without them cannot mean what the GCN program means.
        if (tess_ == nullptr) {
            return Fail("tess_state", "missing tessellation state");
        }
        const Shader::TessellationDataConstantBuffer& constants = tess_->constants;
        if (tess_->input_control_points == 0 || tess_->input_control_points > 32 ||
            tess_->output_control_points == 0 || tess_->output_control_points > 32) {
            return Fail("tess_state", "control point count");
        }
        if (constants.hs_cp_stride == 0 || constants.hs_cp_stride % 16 != 0 ||
            constants.hs_cp_stride / 16 > 32) {
            return Fail("tess_state", "output stride " + std::to_string(constants.hs_cp_stride));
        }
        if (constants.ls_stride == 0 || constants.ls_stride % 16 != 0) {
            return Fail("tess_state", "input stride " + std::to_string(constants.ls_stride));
        }
        if (constants.patch_const_size % 16 != 0) {
            return Fail("tess_state", "patch constant size");
        }
        switch (tess_->primitive) {
        case ::Gcn::TessellationType::Isoline:
        case ::Gcn::TessellationType::Triangle:
        case ::Gcn::TessellationType::Quad:
            break;
        default:
            return Fail("tess_state", "primitive");
        }
    }
    if (stage_ == Stage::Geometry) {
        if (geometry_ == nullptr) {
            // Topology, output count and the copy shader's ring map are draw state, so the
            // module cannot be built without them; guessing would put the outputs elsewhere.
            return Fail("geometry_state", "missing geometry state");
        }
        u32 vertices = 0;
        switch (geometry_->in_primitive) {
        case GeometryInputPrimitive::Points:
            vertices = 1;
            break;
        case GeometryInputPrimitive::Lines:
            vertices = 2;
            break;
        case GeometryInputPrimitive::LinesAdjacency:
            vertices = 4;
            break;
        case GeometryInputPrimitive::Triangles:
            vertices = 3;
            break;
        case GeometryInputPrimitive::TrianglesAdjacency:
            vertices = 6;
            break;
        }
        if (geometry_->input_vertices != vertices) {
            return Fail("geometry_state", "input vertices do not match the topology");
        }
        if (geometry_->output_vertices == 0 || geometry_->output_vertices > 256) {
            return Fail("geometry_state", std::to_string(geometry_->output_vertices));
        }
        if (geometry_->ring_vertices == 0 || geometry_->dwords_per_vertex == 0 ||
            geometry_->invocations == 0 || geometry_->invocations > 32) {
            return Fail("geometry_state", "ring layout");
        }
        for (const GeometryOutput& output : geometry_->outputs) {
            if (output.component >= 4) {
                return Fail("geometry_state",
                            "output component " + std::to_string(output.component));
            }
            if (!output.position && output.location >= 32) {
                return Fail("geometry_state",
                            "output location " + std::to_string(output.location));
            }
        }
    }
    if (stage_ == Stage::Compute) {
        if (compute_ == nullptr) {
            // LocalSize, the TGID SGPRs and the LDS window are module content, not defaults.
            return Fail("compute_info", "missing COMPUTE_* register state");
        }
        // Both native wave64 and paired wave32 keep the guest's 64-lane numbering.
        // The latter uses workgroup scratch, with the control-flow gate below.
        if (subgroup_size_ != 32 && subgroup_size_ != 64) {
            return Fail("wave_size", "compute needs subgroup size 32 or 64");
        }
        u64 threads = 1;
        for (const u32 count : compute_->num_thread) {
            if (count == 0 || count > 1024) {
                return Fail("compute_size", std::to_string(count));
            }
            threads *= count;
        }
        if (threads > 1024) {
            return Fail("compute_size", std::to_string(threads));
        }
        if (compute_->lds_size > 65536 || compute_->lds_size % 4 != 0) {
            return Fail("compute_lds", std::to_string(compute_->lds_size));
        }
        u32 system = compute_->user_data_dwords;
        for (const bool enabled : compute_->tgid_enable) {
            system += enabled ? 1 : 0;
        }
        if (system > Ir::SgprCount) {
            return Fail("compute_userdata", std::to_string(compute_->user_data_dwords));
        }
    }
    if (SplitComputeWave()) {
        bool collective = plan_.swizzle_nodes != 0;
        bool varying_control = false;
        const auto check_control = [&](u32 id) {
            if (id >= program_.values.size()) return;
            const auto& value = program_.Value(id);
            if (value.var == Ir::NoVar) return;
            const auto kind = Ir::VariableOf(value.var).kind;
            varying_control |= !value.uniform && (kind == Ir::VarKind::Scc ||
                kind == Ir::VarKind::Exec || kind == Ir::VarKind::Vcc);
        };
        for (const auto& block : program_.blocks) {
            for (const auto& phi : block.phis) check_control(phi.result);
            for (const auto& inst : block.insts) {
                check_control(inst.result);
                collective |= inst.op == Ir::Op::Ballot || inst.op == Ir::Op::ReadLane ||
                              inst.op == Ir::Op::ReadFirstLane || inst.op == Ir::Op::Barrier;
                if (Ir::IsMemoryOp(inst.op) && inst.imm < program_.mem.size()) {
                    const auto kind = program_.mem[inst.imm].kind;
                    collective |= kind == Ir::MemKind::DataAppend || kind == Ir::MemKind::DataConsume;
                }
            }
        }
        // Lane regions remain selects in split compute. Scalar CFG conditions are uniform
        // within the reconstructed GCN wave; different waves rendezvous independently.
        // Refuse malformed/varying scalar control rather than spin on a missing partner.
        if (collective && varying_control) {
            return Fail("wave32_workgroup_control", "wave collective with varying scalar control");
        }
    }
    if (plan_.swizzle_nodes != 0 && subgroup_size_ != 32 && subgroup_size_ != 64) {
        // A GCN wave has two 32-lane halves; DS_SWIZZLE_B32 never crosses a half. Only a
        // subgroup of exactly 32 or 64 lanes maps each half onto one subgroup: smaller splits a
        // half (the shuffle cannot cross), larger spans more than a wave and breaks the lane
        // numbering. Refuse every other size instead of permuting the wrong lanes.
        return Fail("wave_size", std::to_string(subgroup_size_));
    }
    if (program_.order_fallback && !state_machine_) {
        return Fail("order_fallback", "structured tree did not cover the program");
    }
    if (program_.memory_unsupported != 0) {
        return Fail("memory_unsupported", std::to_string(program_.memory_unsupported));
    }
    if (program_.blocks.empty()) {
        return Fail("empty_program", {});
    }
    for (u32 b = 0; b < cfg_.blocks.size(); ++b) {
        if (dominators_.reachable[b] == 0) {
            continue;
        }
        const Cfg::Block& block = cfg_.blocks[b];
        if (block.succ.size() > 2) {
            return Fail("successors", std::to_string(b));
        }
        for (const Cfg::Edge& edge : block.succ) {
            if (edge.kind == Cfg::EdgeKind::Indirect) {
                return Fail("indirect_branch", std::to_string(b));
            }
        }
        if (block.succ.size() == 2 && !state_machine_ && !IsLoopHeader(b) &&
            controls_[b].selection_merge == Cfg::NoBlock) {
            return Fail("branch_without_merge", std::to_string(b));
        }
    }
    for (const Ir::Block& block : program_.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (inst.op == Ir::Op::Opaque) {
                const std::string name =
                    inst.imm < program_.opaque_names.size() ? program_.opaque_names[inst.imm]
                                                            : "opaque";
                return Fail("opaque_alu", name);
            }
            if (stage_ != Stage::Compute && subgroup_size_ == 32 && inst.op == Ir::Op::ReadLane) {
                bool local = false;
                const auto args = program_.Args(inst);
                if (args.size() >= 2 && args[1] < program_.values.size()) {
                    const auto& value = program_.Value(args[1]);
                    if (value.kind == Ir::ValueKind::Inst && value.block < program_.blocks.size()) {
                        const auto& def = program_.blocks[value.block].insts[value.index];
                        local = def.op == Ir::Op::Const && (def.imm & 63u) < 32;
                    }
                }
                if (!local) return Fail("wave32_readlane", "graphics source may name absent lane 32..63");
            }
            if (inst.op == Ir::Op::Nop) {
                continue;
            }
            if (inst.op == Ir::Op::LaneRegionBegin || inst.op == Ir::Op::LaneRegionEnd ||
                inst.op == Ir::Op::Demote) {
                continue; // spirv_lane_region.cpp / EmitInst
            }
            if (inst.op == Ir::Op::EmitVertex || inst.op == Ir::Op::EndPrimitive) {
                // EmitVertex/EndPrimitive exist only in a geometry program; anywhere else the
                // message is not a GS message and dropping it would lose work.
                if (stage_ != Stage::Geometry) {
                    return Fail("emit_stage", StageName(stage_));
                }
                continue;
            }
            if (inst.op == Ir::Op::Barrier) {
                // S_BARRIER orders the workgroup's LDS accesses. Only compute and the hull
                // stage have a Vulkan workgroup; a domain or fragment barrier has no
                // workgroup to order and is refused.
                if (stage_ != Stage::Compute && stage_ != Stage::Hull) {
                    return Fail("barrier_stage", StageName(stage_));
                }
                continue;
            }
            if (Ir::IsMemoryOp(inst.op)) {
                if (inst.imm >= program_.mem.size()) {
                    return Fail("memory_payload", std::to_string(inst.imm));
                }
                if (!MemorySupported(inst, program_.mem[inst.imm])) {
                    return false;
                }
                continue;
            }
            if (!AluSupported(inst.op)) {
                return Fail("alu_op", Ir::OpName(inst.op));
            }
        }
    }
    return true;
}

bool Builder::EmitInst(const Ir::Block& block, const Ir::Inst& inst) {
    if (inst.op == Ir::Op::Nop) {
        return true;
    }
    if (inst.op == Ir::Op::Barrier) {
        return EmitBarrier();
    }
    if (inst.op == Ir::Op::EmitVertex) {
        module_.OpEmitVertex();
        return true;
    }
    if (inst.op == Ir::Op::EndPrimitive) {
        module_.OpEndPrimitive();
        return true;
    }
    if (inst.op == Ir::Op::Demote) {
        if (stage_ != Stage::Fragment) {
            return true;
        }
        const auto args = program_.Args(inst);
        if (args.empty()) {
            return Fail("demote", "missing condition");
        }
        module_.AddExtension("SPV_EXT_demote_to_helper_invocation");
        module_.AddCapability(spv::Capability::DemoteToHelperInvocation);
        const Sirit::Id keep = As(Value(args[0]), T(Basic::Bool));
        const Sirit::Id inactive_label{module_.OpLabel()};
        const Sirit::Id merge_label{module_.OpLabel()};
        module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(keep, merge_label, inactive_label);
        AddLabel(inactive_label);
        module_.OpDemoteToHelperInvocationEXT();
        module_.OpBranch(merge_label);
        AddLabel(merge_label);
        block_exit_labels_[current_block_] = merge_label;
        return true;
    }
    if (inst.op == Ir::Op::LaneRegionBegin || inst.op == Ir::Op::LaneRegionEnd) {
        return EmitLaneRegion(inst);
    }
    if (inst.op == Ir::Op::Opaque) {
        return Fail("opaque_alu", "unreachable after the supported check");
    }
    if (Ir::IsMemoryOp(inst.op)) {
        if (inst.imm >= program_.mem.size()) {
            return Fail("memory_payload", std::to_string(inst.imm));
        }
        const Ir::MemInfo& mem = program_.mem[inst.imm];
        if ((stage_ == Stage::Hull || stage_ == Stage::Domain) &&
            (mem.kind == Ir::MemKind::SharedLoad || mem.kind == Ir::MemKind::SharedStore)) {
            return EmitTessShared(inst, mem);
        }
        return EmitMemory(block, inst, mem);
    }
    return EmitAlu(block, inst);
}

void Builder::AddLabel(Sirit::Id label) {
    module_.AddLabel(label);
    ++label_epoch_;
}

bool Builder::EmitBlock(const Ir::Block& block) {
    current_block_ = block.order;
    // Per-block memo: lane tests of one mask and the SubgroupLocalInvocationId load. The epoch
    // also changes at every label a selection/lane region opens inside the block.
    lane_bits_.clear();
    lane_load_ = {};
    lane_load_epoch_ = ~u64{0};
    AddLabel(block_labels_[block.order]);
    if (state_machine_) {
        EmitStateMachinePhis(block);
    } else {
        EmitPhis(block);
    }
    if (!state_machine_ && block.cfg_block < controls_.size() &&
        controls_[block.cfg_block].loop_body_label.value != 0) {
        // Keep the guest loop header separate from a nested selection or wave rendezvous.
        // Every edge that named this block now leaves from its body label.
        module_.OpLoopMerge(MergeLabel(block.cfg_block), ContinueLabel(block.cfg_block),
                            spv::LoopControlMask::MaskNone);
        module_.OpBranch(controls_[block.cfg_block].loop_body_label);
        AddLabel(controls_[block.cfg_block].loop_body_label);
        block_exit_labels_[block.order] = controls_[block.cfg_block].loop_body_label;
    }
    for (const Ir::Inst& inst : block.insts) {
        if (!EmitInst(block, inst)) {
            current_block_ = Ir::NoBlock;
            return false;
        }
    }
    if (state_machine_) {
        EmitStateMachineTerminator(block);
    } else {
        EmitTerminator(block);
    }
    current_block_ = Ir::NoBlock;
    return !failed_;
}

bool Builder::Run(std::vector<u32>& out, Error* error) {
    module_.AddCapability(spv::Capability::Shader);
    // A storage image is written or atomically updated; without a concrete format the module
    // needs the without-format capabilities, as the old backend's storage images did.
    for (const auto& resource : plan_.resources) {
        if (resource.kind != Plan::ResourceKind::Image || !IsStorageImageUsage(resource)) {
            continue;
        }
        const ImageSpecialization* spec = ImageSpec(resource.slot);
        const bool formatless = spec == nullptr || spec->format == ImageFormatClass::Unknown;
        if (formatless) {
            module_.AddCapability(spv::Capability::StorageImageWriteWithoutFormat);
            if ((resource.usage & Plan::UsageLoad) != 0) {
                module_.AddCapability(spv::Capability::StorageImageReadWithoutFormat);
            }
        }
    }
    // A vertex module with object motion vectors addresses the session's positions/params
    // buffers by buffer device address, as the old backend's VertexMotion modules do; the
    // module then needs the physical addressing model and its capability. Every other module
    // keeps logical addressing.
    const bool vertex_motion =
        stage_ == Stage::Vertex && vertex_ != nullptr && vertex_->motion_vectors;
    // BB_V2_TABLE: a table read converts the row's device address, which needs the physical
    // addressing model for the whole module.
    const bool paged_compute = stage_ == Stage::Compute && compute_ != nullptr &&
                               compute_->paged_buffer_mask != 0;
    if (ready_ != nullptr && !CheckReady()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    const bool physical =
        vertex_motion || scene_jitter_enabled_ || table_ || paged_compute || ready_ != nullptr;
    module_.SetMemoryModel(physical ? spv::AddressingModel::PhysicalStorageBuffer64
                                    : spv::AddressingModel::Logical,
                           spv::MemoryModel::GLSL450);
    if (physical) {
        module_.AddCapability(spv::Capability::PhysicalStorageBufferAddresses);
        module_.AddExtension("SPV_KHR_physical_storage_buffer");
    }
    if (stage_ == Stage::Fragment) {
        // The old backend's vertex prologue reads the draw parameters from the Vulkan builtins,
        // not from the user data (translate.cpp EmitPrologue); VertexBuiltin declares
        // SPV_KHR_shader_draw_parameters for the module that reads one (see there).
        // The export state (MRT format and component swizzle) is draw-time state, as in the old
        // frontend's BB_SPEC_CONST path: one module per program, the pipeline supplies the values
        // from its key. All ids are declared so the pipeline can pass one uniform block.
        for (u32 id = 0; id < Shader::AbiV2::SpecConstantCount; ++id) {
            SpecConstantU32(id);
        }
    }
    for (const Basic basic : {Basic::Bool, Basic::U16, Basic::I16, Basic::U32, Basic::I32,
                              Basic::U64, Basic::I64, Basic::F16, Basic::F32, Basic::F64}) {
        // bbport Android: Adreno has no shaderFloat64. Declare a double only for a program
        // that computes with one (upstream declares every type in every module).
        if (basic == Basic::F64 && std::ranges::none_of(program_.values, [](const auto& value) {
                return value.type == Ir::Type::F64;
            })) {
            continue;
        }
        Undef(T(basic));
    }
    if (!CollectControl(tree_.root)) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    if (!CheckSupported()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    // The V_INTERP_P2 qualifiers are part of the module (input decorations), so they are resolved
    // from the program and the draw's SPI_PS_INPUT_ADDR before any code is emitted.
    if (!CollectInterpQualifiers()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    if (!DeclareResources()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }

    block_exit_labels_.assign(program_.blocks.size(), Sirit::Id{});
    if (ready_ != nullptr) {
        PrepareLazySharpLoads();
    }
    for (u32 i = 0; i < program_.blocks.size(); ++i) {
        block_labels_[i] = module_.OpLabel();
        module_.Name(block_labels_[i], "block_" + std::to_string(i));
        const u32 cfg_block = program_.blocks[i].cfg_block;
        if (cfg_block < cfg_labels_.size()) {
            cfg_labels_[cfg_block] = block_labels_[i];
        }
    }
    exit_label_ = module_.OpLabel();
    module_.Name(exit_label_, "exit");
    entry_label_ = module_.OpLabel();
    module_.Name(entry_label_, "entry");

    if (state_machine_) {
        sm_state_of_cfg_.assign(cfg_.blocks.size(), 0);
        for (u32 i = 0; i < program_.blocks.size(); ++i) {
            const u32 cfg_block = program_.blocks[i].cfg_block;
            if (cfg_block < sm_state_of_cfg_.size()) {
                sm_state_of_cfg_[cfg_block] = i + 1;
            }
        }
        sm_header_ = module_.OpLabel();
        module_.Name(sm_header_, "sm_header");
        sm_dispatch_ = module_.OpLabel();
        module_.Name(sm_dispatch_, "sm_dispatch");
        sm_join_ = module_.OpLabel();
        module_.Name(sm_join_, "sm_join");
        sm_done_ = module_.OpLabel();
        module_.Name(sm_done_, "sm_done");
        sm_continue_ = module_.OpLabel();
        module_.Name(sm_continue_, "sm_continue");
    }

    const Sirit::Id void_type = module_.TypeVoid();
    fn_type_ = module_.TypeFunction(void_type);
    if (ready_ != nullptr) {
        DeclareReadyReader();
        DeclareReadyIndexPick();
        if (NeedsReadyTyped()) {
            DeclareReadyTyped();
        }
        if (IsVertexClass(stage_) && vertex_ != nullptr && !vertex_->pulled.empty()) {
            DeclareVertexPull();
        }
    } else if (vertex_ != nullptr && !vertex_->pulled.empty()) {
        // Pulled attributes read through the Ready page table; no other module has one.
        Fail("vertex_pull_mode", "pulled vertex attributes need a Ready module");
    }
    main_fn_ = module_.OpFunction(void_type, spv::FunctionControlMask::MaskNone, fn_type_);
    module_.Name(main_fn_, "main");
    AddLabel(entry_label_);
    if (ready_ != nullptr) {
        // BB_V2_READY_LAZY_SHARP: the picked index the two arms merge into. Declared before
        // every other function variable, as the entry block's variables must come first.
        DeclareReadyIndexScratch();
    }
    if (state_machine_) {
        DeclareStateMachine();
    }
    if (ready_ != nullptr) {
        // Function OpVariables must be the first instructions of the first block: declare the
        // wide reader's and the flat prologue's scratch before the page cache's stores land in
        // the entry block.
        DeclareReadyWide();
        DeclareReadyFlat();
        DeclareReadyCache();
        // The flat row's loads are stores/branches, so they follow every declaration.
        EmitReadyFlatPrologue();
    }
    if (SplitComputeWave()) {
        InitWaveSync();
    }
    if (stage_ != Stage::Compute && subgroup_size_ == 32) {
        CollectWaveMasks();
        live_mask_ = BallotMask(ConstBool(true));
    }
    for (u32 id = 0; id < program_.values.size(); ++id) {
        if (program_.Value(id).kind == Ir::ValueKind::Entry) {
            MaterializeEntry(id);
        }
    }
    if (!EmitFragmentClipDistances()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    if (stage_ == Stage::Vertex && table_draw_id_) {
        // BB_V2_TABLE_DRAW_ID: written once in the entry block, before any branch, so every
        // vertex of the draw (and the fragment stage reading the flat varying) sees the row.
        module_.OpStore(TableRowOutput(), TableRowIndex());
    }
    if (!EmitHullCopy()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    if (program_.blocks.empty()) {
        module_.OpBranch(ExitLabel());
    } else if (state_machine_) {
        const u32 entry_ir = cfg_.entry < program_.block_of_cfg.size()
                                 ? program_.block_of_cfg[cfg_.entry]
                                 : Ir::NoBlock;
        if (entry_ir != Ir::NoBlock) {
            for (const Ir::Phi& phi : program_.blocks[entry_ir].phis) {
                module_.OpStore(sm_phi_vars_[phi.result],
                                As(EntryValueOfVar(phi.var, phi.type), TypeOf(phi.type)));
            }
        }
        module_.OpStore(sm_state_var_, ConstU32(StateOf(cfg_.entry)));
        module_.OpBranch(sm_header_);
        AddLabel(sm_header_);
        module_.OpLoopMerge(exit_label_, sm_continue_, spv::LoopControlMask::MaskNone);
        module_.OpBranch(sm_dispatch_);
        AddLabel(sm_dispatch_);
        const Sirit::Id state = module_.OpLoad(T(Basic::U32), sm_state_var_);
        module_.OpSelectionMerge(sm_join_, spv::SelectionControlMask::MaskNone);
        std::vector<Sirit::Literal> literals;
        std::vector<Sirit::Id> labels;
        literals.reserve(program_.blocks.size());
        labels.reserve(program_.blocks.size());
        for (u32 i = 0; i < program_.blocks.size(); ++i) {
            literals.emplace_back(u32(i + 1));
            labels.push_back(block_labels_[i]);
        }
        module_.OpSwitch(state, sm_done_, literals, labels);
    } else {
        module_.OpBranch(block_labels_[0]);
    }
    if (state_machine_) {
        for (const Ir::Block& block : program_.blocks) {
            if (!EmitBlock(block)) {
                if (error != nullptr) {
                    error->reason = reason_;
                    error->detail = detail_;
                }
                return false;
            }
        }
        AddLabel(sm_done_);
        module_.OpBranch(exit_label_);
        AddLabel(sm_join_);
        module_.OpBranch(sm_continue_);
        AddLabel(sm_continue_);
        module_.OpBranch(sm_header_);
    } else {
        for (const Ir::Block& block : program_.blocks) {
            EmitContinueBlocks(block.cfg_block);
            EmitSplitMerges(block.cfg_block);
            if (!EmitBlock(block)) {
                if (error != nullptr) {
                    error->reason = reason_;
                    error->detail = detail_;
                }
                return false;
            }
        }
        EmitContinueBlocks(cfg_.exit);
        EmitSplitMerges(cfg_.exit);
        EmitContinueBlocks(Cfg::NoBlock);
        EmitDeferredSplitMerges();
    }
    AddLabel(exit_label_);
    // Every path that leaves the program reaches the exit block, so the old frontend's vertex
    // epilogue belongs here: it rewrites the position the program stored (depth range, then the
    // window-to-clip conversion), never the control flow. A mod's injection runs after it, on
    // the final clip-space position.
    if (!EmitVertexEpilogue() || !EmitFragmentMotion()) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    module_.OpReturn();
    module_.OpFunctionEnd();

    PatchPhis();
    if (forward_missing_ != 0) {
        Fail("forward_reference", missing_what_);
    }
    if (failed_) {
        if (error != nullptr) {
            error->reason = reason_;
            error->detail = detail_;
        }
        return false;
    }
    const spv::ExecutionModel model =
        IsVertexClass(stage_)     ? spv::ExecutionModel::Vertex
        : stage_ == Stage::Geometry ? spv::ExecutionModel::Geometry
        : stage_ == Stage::Hull     ? spv::ExecutionModel::TessellationControl
        : stage_ == Stage::Domain   ? spv::ExecutionModel::TessellationEvaluation
        : stage_ == Stage::Fragment ? spv::ExecutionModel::Fragment
                                    : spv::ExecutionModel::GLCompute;
    module_.AddEntryPoint(model, main_fn_, "main", std::span<const Sirit::Id>(interfaces_));
    if (stage_ == Stage::Hull) {
        // The control-point pass runs once per output control point; the count is draw state
        // (LS_HS_CONFIG), so it is part of the module and its key.
        module_.AddCapability(spv::Capability::Tessellation);
        module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OutputVertices,
                                 TessPatchSize());
    }
    if (stage_ == Stage::Domain) {
        // The domain topology, the spacing and the winding are Vulkan execution modes, i.e.
        // module content: VGT_TF_PARAM is draw state and must be in the pipeline key.
        module_.AddCapability(spv::Capability::Tessellation);
        switch (tess_->primitive) {
        case ::Gcn::TessellationType::Isoline:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::Isolines);
            break;
        case ::Gcn::TessellationType::Triangle:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::Triangles);
            break;
        case ::Gcn::TessellationType::Quad:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::Quads);
            break;
        }
        switch (tess_->partitioning) {
        case ::Gcn::TessellationPartitioning::Integer:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::SpacingEqual);
            break;
        case ::Gcn::TessellationPartitioning::FracOdd:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::SpacingFractionalOdd);
            break;
        case ::Gcn::TessellationPartitioning::FracEven:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::SpacingFractionalEven);
            break;
        case ::Gcn::TessellationPartitioning::Pow2:
            // Rounds factors to powers of two; Vulkan has no such spacing, integer spacing is
            // the closest (the old backend warns and does the same).
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::SpacingEqual);
            break;
        }
        module_.AddExecutionMode(main_fn_,
                                 tess_->topology == ::Gcn::TessellationTopology::TriangleCcw
                                     ? spv::ExecutionMode::VertexOrderCcw
                                     : spv::ExecutionMode::VertexOrderCw);
    }
    if (stage_ == Stage::Geometry) {
        // Topology, output count and instance count are execution modes, i.e. module content, so
        // they come from GeometryInfo and belong to the module key.
        module_.AddCapability(spv::Capability::Geometry);
        switch (geometry_->in_primitive) {
        case GeometryInputPrimitive::Points:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::InputPoints);
            break;
        case GeometryInputPrimitive::Lines:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::InputLines);
            break;
        case GeometryInputPrimitive::LinesAdjacency:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::InputLinesAdjacency);
            break;
        case GeometryInputPrimitive::Triangles:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::Triangles);
            break;
        case GeometryInputPrimitive::TrianglesAdjacency:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::InputTrianglesAdjacency);
            break;
        }
        switch (geometry_->out_primitive) {
        case GeometryOutputPrimitive::Points:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OutputPoints);
            break;
        case GeometryOutputPrimitive::LineStrip:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OutputLineStrip);
            break;
        case GeometryOutputPrimitive::TriangleStrip:
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OutputTriangleStrip);
            break;
        }
        module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OutputVertices,
                                 geometry_->output_vertices);
        if (geometry_->invocations > 1) {
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::Invocations,
                                     geometry_->invocations);
        }
    }
    if (stage_ == Stage::Fragment) {
        module_.AddExecutionMode(main_fn_, spv::ExecutionMode::OriginUpperLeft);
        if (writes_depth_) {
            module_.AddExecutionMode(main_fn_, spv::ExecutionMode::DepthReplacing);
        }
    }
    if (stage_ == Stage::Compute) {
        // The workgroup shape is dispatch state, so it is part of the module and its key.
        module_.AddExecutionMode(main_fn_, spv::ExecutionMode::LocalSize,
                                 compute_->num_thread[0], compute_->num_thread[1],
                                 compute_->num_thread[2]);
    }
    // The FP modes are stage state: GCN applies the program's FP_DENORM/FP_ROUND registers and
    // the old backend turns them into the execution modes below. Without them the driver runs
    // the module with the modes of whatever shader set them before, which an iterative program
    // (inFAMOUS's particle compute) turns into different data over a few frames. SPIR-V 1.3
    // needs the extension for both the capability and the modes (the old backend declares it too).
    const FloatModes* float_modes = float_modes_ != nullptr
                                        ? float_modes_
                                        : (compute_ != nullptr ? &compute_->float_modes : nullptr);
    if (float_modes != nullptr && (float_modes->denorm_flush32 || float_modes->denorm_flush16 ||
                                   float_modes->denorm_flush64 || float_modes->denorm_preserve16 ||
                                   float_modes->denorm_preserve64 || float_modes->round_to_zero32 ||
                                   float_modes->round_to_zero16 || float_modes->round_to_zero64 ||
                                   float_modes->signed_zero_inf_nan16 ||
                                   float_modes->signed_zero_inf_nan32 ||
                                   float_modes->signed_zero_inf_nan64)) {
        module_.AddExtension("SPV_KHR_float_controls");
        const auto add = [&](bool enabled, spv::Capability capability, spv::ExecutionMode mode,
                             u32 width) {
            if (enabled) {
                module_.AddCapability(capability);
                module_.AddExecutionMode(main_fn_, mode, width);
            }
        };
        add(float_modes->denorm_flush32, spv::Capability::DenormFlushToZero,
            spv::ExecutionMode::DenormFlushToZero, 32);
        add(float_modes->denorm_flush16, spv::Capability::DenormFlushToZero,
            spv::ExecutionMode::DenormFlushToZero, 16);
        add(float_modes->denorm_flush64, spv::Capability::DenormFlushToZero,
            spv::ExecutionMode::DenormFlushToZero, 64);
        add(float_modes->denorm_preserve16, spv::Capability::DenormPreserve,
            spv::ExecutionMode::DenormPreserve, 16);
        add(float_modes->denorm_preserve64, spv::Capability::DenormPreserve,
            spv::ExecutionMode::DenormPreserve, 64);
        add(float_modes->round_to_zero32, spv::Capability::RoundingModeRTZ,
            spv::ExecutionMode::RoundingModeRTZ, 32);
        add(float_modes->round_to_zero16, spv::Capability::RoundingModeRTZ,
            spv::ExecutionMode::RoundingModeRTZ, 16);
        add(float_modes->round_to_zero64, spv::Capability::RoundingModeRTZ,
            spv::ExecutionMode::RoundingModeRTZ, 64);
        add(float_modes->signed_zero_inf_nan16, spv::Capability::SignedZeroInfNanPreserve,
            spv::ExecutionMode::SignedZeroInfNanPreserve, 16);
        add(float_modes->signed_zero_inf_nan32, spv::Capability::SignedZeroInfNanPreserve,
            spv::ExecutionMode::SignedZeroInfNanPreserve, 32);
        add(float_modes->signed_zero_inf_nan64, spv::Capability::SignedZeroInfNanPreserve,
            spv::ExecutionMode::SignedZeroInfNanPreserve, 64);
    }
    if (program_hash_ != 0) {
        // A mod is bound to the GCN program, not to a module revision: the module bytes change
        // with every translator edit, the program's name does not. The debug section carries it
        // as OpSource's file name so the shader-mod layer can find the replacement by name and
        // name its dumps GCN_<stage>_<hash>.spv. OpString must precede the OpSource that uses it.
        std::array<char, 32> name{};
        std::snprintf(name.data(), name.size(), "GCN_%s_%016llx", StageTag(stage_),
                      static_cast<unsigned long long>(program_hash_));
        const Sirit::Id file = module_.String(name.data());
        module_.Source(spv::SourceLanguage::Unknown, 0u, file);
    }
    out = module_.Assemble();
    if (!out.empty()) {
        // The SPIR-V magic is derived from the contributor table: a tampered table makes every
        // module emitted here fail vkCreateShaderModule, and pipeline_store_v2 rejects the cache.
        out[0] = BbContributors::SpirvHeaderMagic();
    }
    if (error != nullptr) {
        error->uses_flat_ud = uses_flat_ud_;
    }
    return true;
}

} // namespace GcnV2::Spirv

#include "shader/v2/spirv/spirv.h"

namespace GcnV2::Spirv {

bool Generate(const Ir::Program& program, const Cfg::Program& cfg,
              const Cfg::Dominators& dominators, const Cfg::Tree& tree, const Plan::Plan& plan,
              Stage stage, std::vector<u32>& out, Error* error,
              const VertexExportMap* exports, u32 subgroup_size, const ComputeInfo* compute,
              const GeometryInfo* geometry, const TessellationInfo* tess,
              u32 user_data_binding, const VertexStageInfo* vertex,
              const FragmentStageInfo* fragment, u32 user_data_mask, bool user_data_vertex,
              bool buffer_offsets, const FloatModes* float_modes,
              const Inject::Program* injection, const BindlessInfo* bindless, bool table,
              bool table_draw_id, u64 program_hash, const ReadyInfo* ready, Plan::VsRole vs_role,
              const Plan::UpscaleHints* upscale) {
    Builder builder{program, cfg, dominators, tree, plan, stage, program_hash, exports,
                    subgroup_size, compute, geometry, tess, user_data_binding, user_data_mask,
                    user_data_vertex, buffer_offsets, vertex, fragment, float_modes, injection,
                    bindless, table, table_draw_id, ready, vs_role, upscale};
    return builder.Run(out, error);
}

} // namespace GcnV2::Spirv
