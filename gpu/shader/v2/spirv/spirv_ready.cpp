// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shader/profile.h"
#include "shader/v2/spirv/spirv_builder.h"

#include "shim/bb_env.h"

#include <string>

namespace GcnV2::Spirv {
namespace {
/// BB_V2_READY_CENSUS: the detail names one class the census counts, so the refusal string must
/// start with a stable token (the first flag in the list is the class, the rest is context).
std::string BufferUsageDetail(u32 usage) {
    std::string detail;
    const auto add = [&](const char* name) {
        if (!detail.empty()) detail += ",";
        detail += name;
    };
    if ((usage & Plan::UsageWrite) != 0) add("write");
    if ((usage & Plan::UsageStore) != 0) add("store");
    if ((usage & Plan::UsageAtomic) != 0) add("atomic");
    if ((usage & Plan::UsageFormatted) != 0) add("formatted");
    if ((usage & Plan::UsageTyped) != 0) add("typed");
    return "usage=" + detail;
}

/// BB_V2_READY_LANE_OPS: the memory kinds a Ready module may carry that touch no guest memory.
/// DS_SWIZZLE_B32 permutes lanes through subgroup shuffles; the cache operations are a no-op in
/// the v2 emitter. LDS is not here: Vulkan forbids Workgroup storage in a graphics stage, so the
/// lowering check would refuse it right after this one. GDS append/consume reach guest memory.
bool LaneOnlyMemory(Ir::MemKind kind) {
    switch (kind) {
    case Ir::MemKind::Swizzle:
    case Ir::MemKind::CacheOp:
        return true;
    default:
        return false;
    }
}

/// The class the refusal names: the first flag of the detail is what a run reads to tell which
/// relaxation would move the program (the census keys on the `ready_memory` prefix only).
const char* MemKindLabel(Ir::MemKind kind) {
    switch (kind) {
    case Ir::MemKind::ScalarLoad: return "scalar-load";
    case Ir::MemKind::BufferLoad: return "v#-load";
    case Ir::MemKind::BufferStore: return "v#-store";
    case Ir::MemKind::BufferAtomic: return "v#-atomic";
    case Ir::MemKind::Swizzle: return "swizzle";
    case Ir::MemKind::ImageSample: return "image-sample";
    case Ir::MemKind::ImageGather: return "image-gather";
    case Ir::MemKind::ImageLoad: return "image-load";
    case Ir::MemKind::ImageStore: return "image-store";
    case Ir::MemKind::ImageAtomic: return "image-atomic";
    case Ir::MemKind::ImageQuery: return "image-query";
    case Ir::MemKind::SharedLoad: return "lds-load";
    case Ir::MemKind::SharedStore: return "lds-store";
    case Ir::MemKind::SharedAtomic: return "lds-atomic";
    case Ir::MemKind::DataAppend: return "gds-append";
    case Ir::MemKind::DataConsume: return "gds-consume";
    case Ir::MemKind::Export: return "export";
    case Ir::MemKind::Interp: return "interp";
    case Ir::MemKind::Clock: return "memtime";
    case Ir::MemKind::CacheOp: return "cache-op";
    }
    return "unknown";
}
} // namespace

// The one-walk in-page test compares offsets from PageTableBase: `aligned` (address & ~3) must
// stay in the page `address` was translated from, so the window base may not split a dword. The
// constant is 2^35, i.e. page aligned (stricter than the alignment the arithmetic needs).
static_assert((Shader::PageTableBase & 0xFFF) == 0, "page cache assumes a page-aligned window");

bool IsLoweredStageBufferResource(const Ir::Program& program, const Plan::Plan& plan, Stage stage,
                                  u32 slot) noexcept {
    if (slot >= plan.resources.size() || plan.resources[slot].kind != Plan::ResourceKind::Buffer) {
        return false;
    }
    if (stage != Stage::Hull && stage != Stage::Export && stage != Stage::Geometry) {
        return false;
    }
    bool seen = false;
    for (const Ir::Block& block : program.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= program.mem.size() ||
                inst.imm >= plan.node_slots.size() || plan.node_slots[inst.imm] != slot) {
                continue;
            }
            seen = true;
            const Ir::MemInfo& mem = program.mem[inst.imm];
            if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
                return false;
            }
            if (stage == Stage::Hull) {
                if (mem.kind != Ir::MemKind::BufferStore) {
                    return false;
                }
                continue;
            }
            const bool ring = (mem.flags & (Ir::MemGlc | Ir::MemSlc)) == (Ir::MemGlc | Ir::MemSlc);
            if (!ring) {
                return false;
            }
            if (stage == Stage::Export && mem.kind != Ir::MemKind::BufferStore) {
                return false;
            }
            if (stage == Stage::Geometry && mem.kind != Ir::MemKind::BufferLoad &&
                mem.kind != Ir::MemKind::BufferStore) {
                return false;
            }
        }
    }
    return seen;
}

bool Builder::IsLoweredStageInst(const Ir::Inst& inst, const Ir::MemInfo& mem) const {
    if ((mem.flags & (Ir::MemTyped | Ir::MemFormatted)) != 0) {
        return false;
    }
    if (stage_ == Stage::Hull && mem.kind == Ir::MemKind::BufferStore) {
        const auto args = program_.Args(inst);
        return mem.soffset_arg != Ir::NoArg && mem.soffset_arg < args.size() &&
               TessFactorBuffer(args[mem.soffset_arg]) &&
               (mem.flags & (Ir::MemIdxen | Ir::MemAddr64)) == 0;
    }
    if ((stage_ == Stage::Export || stage_ == Stage::Geometry) &&
        (mem.flags & (Ir::MemGlc | Ir::MemSlc)) == (Ir::MemGlc | Ir::MemSlc)) {
        if (stage_ == Stage::Export) {
            return mem.kind == Ir::MemKind::BufferStore;
        }
        return mem.kind == Ir::MemKind::BufferLoad || mem.kind == Ir::MemKind::BufferStore;
    }
    return false;
}

bool Builder::CheckReady() {
    const bool stage_ok =
        stage_ == Stage::Vertex || stage_ == Stage::Fragment ||
        (ready_->multistage &&
         (stage_ == Stage::Local || stage_ == Stage::Export || stage_ == Stage::Hull ||
          stage_ == Stage::Domain || stage_ == Stage::Geometry));
    if (!stage_ok || table_ || bindless_ != nullptr || injection_ != nullptr ||
        ready_->page_shift < 12 || ready_->page_shift > 30 ||
        (vertex_ != nullptr && vertex_->motion_vectors && !ready_->allow_motion)) {
        return Fail("ready_mode", "Ready requires a supported graphics stage and valid page shift");
    }
    if (ready_->multistage && (!ready_->flat_roots || !ready_->tsharp_index)) {
        return Fail("ready_multistage",
                    "multistage Ready requires flat_roots and the T#/S# index push block");
    }
    if ((stage_ == Stage::Hull || stage_ == Stage::Domain) && tess_ == nullptr) {
        return Fail("tess_state", "missing tessellation state");
    }
    if (stage_ == Stage::Geometry && geometry_ == nullptr) {
        return Fail("geometry_state", "missing geometry state");
    }
    const bool tess_lds =
        stage_ == Stage::Local || stage_ == Stage::Hull || stage_ == Stage::Domain;
    if ((plan_.shared_uses != 0 && !tess_lds) || plan_.gds_uses != 0) {
        return Fail("ready_memory", "shared or GDS memory outside tessellation patch I/O");
    }
    // The flat row's BDA sits after the T#/S# index block in the push data; a module without
    // that block would disagree with the pipeline layout's 240-byte range.
    if (ready_->flat_roots && !ready_->tsharp_index) {
        return Fail("ready_flat", "flat roots need the T#/S# index push block");
    }
    // BB_V2_GPU_FLAT_PREP: the compact block carries pass constants and a row id only; every
    // per-draw field comes from the row, so the row features must be on.
    if (ready_->gpu_flat_prep && (!ready_->flat_roots || !ready_->tsharp_index)) {
        return Fail("ready_gpu_prep", "GPU flat prep needs the flat row and index block");
    }
    // BB_V2_READY_TYPED: a read-only V# may be a TBUFFER_LOAD_FORMAT_* target. Its dfmt/nfmt
    // are instruction bits (not draw state), so the module decodes them at run time and the
    // Ready key stays content-independent. Writes, stores, atomics, BUFFER_*_FORMAT_* (the
    // format comes from the draw's V#) and formats the decoder does not lower stay refusals.
    // BB_V2_READY_FORMATTED lifts the BUFFER_*_FORMAT_* read: the module decodes the draw's
    // V#[3] at run time too, so the read is admitted with every write/store/atomic still out.
    const bool ready_typed = bb_env_on("BB_V2_READY_TYPED") != 0;
    const bool ready_formatted = ready_->allow_formatted;
    for (const auto& resource : plan_.resources) {
        if (resource.kind == Plan::ResourceKind::Constant) {
            continue; // S_LOAD addresses are evaluated from SSA, including nested SRT pointers.
        }
        if (tess_lds && resource.kind == Plan::ResourceKind::Shared) {
            continue; // LS/HS/DS patch interface lowered directly to stage I/O.
        }
        if (resource.kind == Plan::ResourceKind::Buffer) {
            if (ready_->multistage &&
                IsLoweredStageBufferResource(program_, plan_, stage_, resource.slot)) {
                continue; // Lowered Hull factor store or ES/GS ring load/store.
            }
            if (resource.source_count != 4) {
                return Fail("ready_resource",
                            "v#-words=" + std::to_string(resource.source_count));
            }
            const u32 typed_mask = ready_typed ? 0u : u32(Plan::UsageTyped);
            const u32 formatted_mask = ready_formatted ? 0u : u32(Plan::UsageFormatted);
            const u32 bad_usage = resource.usage & (Plan::UsageWrite | Plan::UsageStore |
                                                    Plan::UsageAtomic | formatted_mask |
                                                    typed_mask);
            if (bad_usage != 0) {
                const char* const cls =
                    (bad_usage & Plan::UsageWrite) != 0     ? "v#-write"
                    : (bad_usage & Plan::UsageStore) != 0   ? "v#-store"
                    : (bad_usage & Plan::UsageAtomic) != 0  ? "v#-atomic"
                    : (bad_usage & Plan::UsageFormatted) != 0 ? "v#-formatted"
                                                              : "v#-typed";
                return Fail("ready_resource",
                            std::string(cls) + " " + BufferUsageDetail(bad_usage));
            }
            continue;
        }
        if (ready_->allow_images && resource.kind == Plan::ResourceKind::Sampler) {
            if (resource.source_count != 4) {
                return Fail("ready_resource",
                            "s#-words=" + std::to_string(resource.source_count));
            }
            continue;
        }
        if (ready_->allow_images && resource.kind == Plan::ResourceKind::Image) {
            if (resource.source_count != 8) {
                return Fail("ready_resource",
                            "t#-words=" + std::to_string(resource.source_count));
            }
            if ((resource.usage & Plan::UsageWrite) != 0) {
                return Fail("ready_resource", "t#-write");
            }
            if ((resource.usage & Plan::UsageStore) != 0) {
                return Fail("ready_resource", "t#-store");
            }
            if ((resource.usage & Plan::UsageAtomic) != 0) {
                return Fail("ready_resource", "t#-atomic");
            }
            if (IsStorageImageUsage(resource)) {
                return Fail("ready_resource", "t#-storage");
            }
            if (!ImageBindlessEligible(resource, ImageSpec(resource.slot), true)) {
                return Fail("ready_resource", "t#-bindless");
            }
            continue;
        }
        return Fail("ready_resource", std::string("kind=") + Plan::ResourceKindName(resource.kind));
    }
    for (const Ir::Block& block : program_.blocks) {
        for (const Ir::Inst& inst : block.insts) {
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= program_.mem.size()) {
                continue;
            }
            const u32 mem_idx = inst.imm;
            const auto& mem = program_.mem[mem_idx];
            const bool lowered_stage_io = ready_->multistage && IsLoweredStageInst(inst, mem);
            const bool tess_patch_lds =
                ready_->multistage && tess_lds &&
                (mem.kind == Ir::MemKind::SharedLoad || mem.kind == Ir::MemKind::SharedStore);
            if (ready_typed && (mem.flags & Ir::MemTyped) != 0) {
                // The typed read decodes the instruction's own format, so an unsupported dfmt/nfmt
                // must fall back before the module is generated (the emitter would fail with
                // buffer_form, which is not a Ready refusal and loses the old path). A TFE load's
                // status word has no Ready lowering and would be decoded as a format component.
                if ((mem.flags & Ir::MemTfe) != 0) {
                    return Fail("ready_resource", "v#-typed tfe");
                }
                const Plan::BufferFormat format = Plan::FormatOfInstruction(mem.dfmt, mem.nfmt);
                if (mem.kind != Ir::MemKind::BufferLoad || !format.valid ||
                    !ReadyTypedFormatDecodable(format)) {
                    return Fail("ready_resource",
                                "v#-typed dfmt=" + std::to_string(mem.dfmt) +
                                    " nfmt=" + std::to_string(mem.nfmt));
                }
            }
            if (ready_formatted && (mem.flags & Ir::MemTyped) == 0 &&
                (mem.flags & Ir::MemFormatted) != 0) {
                // The descriptor's format is only known at draw time, so the module carries the
                // runtime decoder; there is no per-format admission to make here. A TFE status
                // word has no Ready lowering, and the emitter would reach it as a format
                // component: refuse the program instead of failing mid-module with buffer_form.
                // A formatted store/atomic was already refused by the resource's usage.
                if ((mem.flags & Ir::MemTfe) != 0) {
                    return Fail("ready_resource", "v#-formatted tfe");
                }
                // An LDS MUBUF has no guest address; the emitter would only refuse it later as
                // buffer_form, which is not a Ready refusal class.
                if ((mem.flags & Ir::MemLds) != 0) {
                    return Fail("ready_resource", "v#-formatted lds");
                }
                if (mem.kind != Ir::MemKind::BufferLoad) {
                    return Fail("ready_resource",
                                std::string("v#-formatted ") + MemKindLabel(mem.kind));
                }
            }
            const bool is_image_op = mem.kind == Ir::MemKind::ImageSample ||
                                     mem.kind == Ir::MemKind::ImageGather ||
                                     mem.kind == Ir::MemKind::ImageLoad ||
                                     mem.kind == Ir::MemKind::ImageQuery;
            const bool lane_only = ready_->lane_ops && LaneOnlyMemory(mem.kind);
            if (mem.kind != Ir::MemKind::ScalarLoad && mem.kind != Ir::MemKind::BufferLoad &&
                mem.kind != Ir::MemKind::Export && mem.kind != Ir::MemKind::Interp &&
                !(ready_->allow_images && is_image_op) && !lane_only && !lowered_stage_io &&
                !tess_patch_lds) {
                return Fail("ready_memory", std::string("memory operation outside the Ready "
                                                        "read-only subset: ") +
                                                MemKindLabel(mem.kind));
            }
            if (!lowered_stage_io && (mem.resource_arg != Ir::NoArg || is_image_op) &&
                (mem_idx >= plan_.node_slots.size() || plan_.node_slots[mem_idx] == Plan::NoSlot ||
                 plan_.node_slots[mem_idx] >= plan_.resources.size())) {
                return Fail("ready_dynamic", is_image_op ? "untraced T#" : "untraced V#");
            }
            if (is_image_op) {
                const std::string_view mem_name =
                    mem.name < program_.mem_names.size()
                        ? std::string_view(program_.mem_names[mem.name])
                        : std::string_view{};
                const bool needs_sampler =
                    mem.kind == Ir::MemKind::ImageSample ||
                    mem.kind == Ir::MemKind::ImageGather ||
                    (mem.kind == Ir::MemKind::ImageQuery &&
                     !mem_name.starts_with("IMAGE_GET_RESINFO"));
                if (needs_sampler &&
                    (mem.sampler_arg == Ir::NoArg || mem_idx >= plan_.node_sampler_slots.size() ||
                     plan_.node_sampler_slots[mem_idx] == Plan::NoSlot ||
                     plan_.node_sampler_slots[mem_idx] >= plan_.resources.size())) {
                    return Fail("ready_dynamic", "untraced S#");
                }
            }
        }
    }
    return true;
}

Sirit::Id Builder::ReadyPush() {
    if (push_data_var_.value != 0) {
        return push_data_var_;
    }
    const auto u32_type = T(Basic::U32);
    const auto f32 = T(Basic::F32);
    if (ready_ != nullptr && ready_->gpu_flat_prep) {
        // BB_V2_GPU_FLAT_PREP: 48 bytes of pass constants and the 4-byte draw row id. Members 0..3
        // are the viewport scale/offset pair the modules already read through ReadyPushWord(2..5).
        std::vector<Sirit::Id> members{f32, f32, f32, f32, u32_type, u32_type, u32_type,
                                       u32_type, u32_type, u32_type, u32_type, u32_type,
                                       u32_type};
        const auto block = module_.TypeStruct(members);
        module_.Decorate(block, spv::Decoration::Block);
        module_.Name(block, "ReadyCompactPassPush");
        for (u32 i = 0; i < members.size(); ++i) {
            module_.MemberDecorate(block, i, spv::Decoration::Offset, i * 4u);
        }
        push_data_var_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::PushConstant, block),
                                                   spv::StorageClass::PushConstant);
        return push_data_var_;
    }
    const auto ud = module_.TypeArray(u32_type, ConstU32(16));
    module_.Decorate(ud, spv::Decoration::ArrayStride, 4u);
    std::vector<Sirit::Id> members{ud, ud, f32, f32, f32, f32, u32_type, u32_type, u32_type,
                                   u32_type, u32_type, u32_type};
    if (ready_->tsharp_index) {
        // BB_V2_READY_TSHARP_INDEX: members 12..19 and 20..27 are the packed u16 image and
        // sampler indices; the fragment entries come first, the vertex stage's after them.
        members.resize(Shader::AbiV2::ReadyFirstSamplerIndexMember +
                       Shader::AbiV2::ReadyIndexWords, u32_type);
    }
    if (ready_->tsharp_index && ready_->flat_roots) {
        // BB_V2_READY_FLAT_ROOTS: members 28..29 are the flat row's BDA (240 bytes, still under
        // the 256-byte push limit the flag is admitted for).
        members.resize(Shader::AbiV2::ReadyFirstFlatMember + 2u, u32_type);
    }
    const auto block = module_.TypeStruct(members);
    module_.Decorate(block, spv::Decoration::Block);
    module_.Name(block, "ReadyPushData");
    for (u32 i = 0; i < members.size(); ++i) {
        module_.MemberDecorate(block, i, spv::Decoration::Offset,
                               i < 2 ? i * 64u : 128u + (i - 2u) * 4u);
    }
    push_data_var_ = module_.AddGlobalVariable(Ptr(spv::StorageClass::PushConstant, block),
                                               spv::StorageClass::PushConstant);
    return push_data_var_;
}

Sirit::Id Builder::ReadyCompactWord(u32 member) {
    const auto type = T(member <= 3 ? Basic::F32 : Basic::U32);
    const auto value = module_.OpLoad(type, module_.OpAccessChain(
        Ptr(spv::StorageClass::PushConstant, type), ReadyPush(), ConstU32(member)));
    return AsU32(NoteType(value, type));
}

Sirit::Id Builder::ReadyPushWord(u32 member) {
    if (ready_ != nullptr && ready_->gpu_flat_prep) {
        // The compact block renumbers the fields: viewports keep 0..3 (logical 2..5), the pass
        // words move to 4..9, and the row base replaces the pushed flat BDA.
        switch (member) {
        case 2: return ReadyCompactWord(0);
        case 3: return ReadyCompactWord(1);
        case 4: return ReadyCompactWord(2);
        case 5: return ReadyCompactWord(3);
        case 6: return ReadyCompactWord(4);
        case 7: return ReadyCompactWord(5);
        case 8: return ReadyCompactWord(6);
        case 9: return ReadyCompactWord(7);
        case 10: return ReadyCompactWord(8);
        case 11: return ReadyCompactWord(9);
        case 28: return ReadyCompactWord(10);
        case 29: return ReadyCompactWord(11);
        default: return ConstU32(0);
        }
    }
    const auto type = T(member >= 2 && member <= 5 ? Basic::F32 : Basic::U32);
    const auto value = module_.OpLoad(type, module_.OpAccessChain(
        Ptr(spv::StorageClass::PushConstant, type), ReadyPush(), ConstU32(member)));
    return AsU32(NoteType(value, type));
}

Sirit::Id Builder::ReadyRowBdaInline() {
    // rows_base + draw_id * row_stride: the pass block names the row buffer and the draw's id is
    // the only per-draw value. A zero base (the flag's fallback) yields zero, so a row read stays
    // behind the caller's non-zero guard.
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto base = ReadyPointer(ReadyCompactWord(10), ReadyCompactWord(11));
    const auto draw_word = ReadyCompactWord(12);
    const auto draw = module_.OpUConvert(u64_type, draw_word);
    const auto stride = ConstU64(Shader::AbiV2::ReadyGpuRowBytes(
        ready_ != nullptr && ready_->multistage, ready_ != nullptr && ready_->nested_srt));
    const auto offset = module_.OpIMul(u64_type, draw, stride);
    const auto row = module_.OpIAdd(u64_type, base, offset);
    // ReadyCompactNoRow names no row, and a zero base means no row buffer was pushed: every
    // caller's non-zero guard then keeps the fallback instead of loading from address 0+offset.
    const auto has_base = module_.OpINotEqual(b1, base, ConstU64(0));
    const auto has_draw = module_.OpINotEqual(b1, draw_word,
                                              ConstU32(Shader::AbiV2::ReadyCompactNoRow));
    return module_.OpSelect(u64_type, module_.OpLogicalAnd(b1, has_base, has_draw),
                            row, ConstU64(0));
}

Sirit::Id Builder::ReadyRowWord(u32 byte_offset) {
    const auto u32_type = T(Basic::U32);
    const auto b1 = T(Basic::Bool);
    const auto u64_type = T(Basic::U64);
    const auto row = module_.OpLoad(u64_type, ready_row_bda_var_);
    const auto zero = ReadyZeroBda();
    const auto valid = module_.OpINotEqual(b1, row, ConstU64(0));
    const auto address = module_.OpSelect(
        u64_type, valid, module_.OpIAdd(u64_type, row, ConstU64(byte_offset)), zero);
    auto value = ReadyBdaLoad(u32_type, address, 4u);
    if (ready_->uniform_flat) {
        // BB_V2_READY_UNIFORM_FLAT: the row and this word's offset are the same for every lane.
        value = ReadyBroadcast(value);
    }
    return value;
}

Sirit::Id Builder::ReadyZeroBda() {
    if (ready_ != nullptr && ready_->slim_6mrt && ready_zero_bda_var_.value != 0) {
        return module_.OpLoad(T(Basic::U64), ready_zero_bda_var_);
    }
    return ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
}

Sirit::Id Builder::ReadyPointer(Sirit::Id low, Sirit::Id high) {
    return module_.OpBitwiseOr(T(Basic::U64), module_.OpUConvert(T(Basic::U64), low),
        module_.OpShiftLeftLogical(T(Basic::U64), module_.OpUConvert(T(Basic::U64), high),
                                   ConstU64(32)));
}

Sirit::Id Builder::ReadyBdaLoad(Sirit::Id type, Sirit::Id address, u32 alignment,
                                bool force_non_writable) {
    // BB_V2_READY_BDA_CONST: the raw pointer gives the driver no access decoration, so a
    // read-only guest load looks writable and can stay a vector VMEM load. A one-member Block
    // with NonWritable carries the same address and bytes with the read-only access flag.
    if (ready_ == nullptr || (!ready_->bda_const && !force_non_writable) ||
        type.value == 0 || address.value == 0) {
        const auto ptr = module_.OpConvertUToPtr(
            Ptr(spv::StorageClass::PhysicalStorageBuffer, type), address);
        return NoteType(module_.OpLoad(type, ptr, spv::MemoryAccessMask::Aligned, alignment),
                        type);
    }
    auto it = bda_block_types_.find(type.value);
    if (it == bda_block_types_.end()) {
        const auto block = module_.TypeStruct(type);
        module_.Decorate(block, spv::Decoration::Block);
        module_.MemberDecorate(block, 0u, spv::Decoration::Offset, 0u);
        module_.MemberDecorate(block, 0u, spv::Decoration::NonWritable);
        it = bda_block_types_.emplace(type.value, block).first;
    }
    const auto block_ptr = module_.OpConvertUToPtr(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, it->second), address);
    const auto member = module_.OpAccessChain(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, type), block_ptr, ConstU32(0));
    return NoteType(module_.OpLoad(type, member, spv::MemoryAccessMask::Aligned, alignment),
                    type);
}

void Builder::DeclareReadyReader() {
    // Keep the address translation in a separate function. Inline selections would split a
    // GCN loop header between its phis and OpLoopMerge, violating structured SPIR-V rules.
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto storage = spv::StorageClass::StorageBuffer;
    // BB_V2_READY_PAGE_CACHE: the page table is one 64-bit BDA per page, so the cached reader
    // loads an entry as one word instead of two. The binding is the same storage buffer.
    const bool page_cache = ready_->page_cache && ready_->cost == 0;
    Sirit::Id pt{};
    if (page_cache) {
        const auto array = module_.TypeRuntimeArray(u64_type);
        module_.Decorate(array, spv::Decoration::ArrayStride, 8u);
        const auto block = module_.TypeStruct(array);
        module_.Decorate(block, spv::Decoration::Block);
        module_.MemberDecorate(block, 0u, spv::Decoration::Offset, 0u);
        pt = module_.AddGlobalVariable(Ptr(storage, block), storage);
    } else {
        pt = module_.AddGlobalVariable(Ptr(storage, BufferStruct()), storage);
    }
    module_.Name(pt, "ready_page_table");
    module_.Decorate(pt, spv::Decoration::DescriptorSet, Shader::AbiV2::ReadySet);
    module_.Decorate(pt, spv::Decoration::Binding, Shader::AbiV2::ReadyPageTableBinding);
    module_.Decorate(pt, spv::Decoration::NonWritable);
    const auto type = module_.TypeFunction(u32_type, u64_type);
    ready_read_fn_ = module_.OpFunction(u32_type, spv::FunctionControlMask::Inline, type);
    module_.Name(ready_read_fn_, "ready_read_aligned_u32");
    const auto address = module_.OpFunctionParameter(u64_type);
    module_.AddLabel(module_.OpLabel());
    if (ready_->cost == 1) {
        // BB_V2_READY_COST=nopage: the whole guest read (walk and physical load) is gone.
        module_.OpReturnValue(ConstU32(0));
        module_.OpFunctionEnd();
    } else {
        const auto relative =
            module_.OpISub(u64_type, address, ConstU64(Shader::PageTableBase));
        // Unsigned subtraction also rejects addresses below the window. Clamp the table index
        // before loading: OpSelect after an out-of-bounds load cannot protect the device.
        const auto in_window =
            module_.OpULessThan(b1, relative, ConstU64(Shader::PageTableSpan));
        const auto page = module_.OpSelect(u64_type, in_window,
            module_.OpShiftRightLogical(u64_type, relative, ConstU64(ready_->page_shift)),
            ConstU64(0));
        Sirit::Id base{};
        if (page_cache) {
            // One 64-bit load of the page's BDA (the table is a u64 array in this view).
            base = module_.OpLoad(u64_type, module_.OpAccessChain(
                Ptr(storage, u64_type), pt, ConstU32(0), module_.OpUConvert(u32_type, page)));
        } else {
            const auto index =
                module_.OpIMul(u32_type, module_.OpUConvert(u32_type, page), ConstU32(2));
            const auto word = [&](Sirit::Id i) {
                return module_.OpLoad(u32_type,
                    module_.OpAccessChain(Ptr(storage, u32_type), pt, ConstU32(0), i));
            };
            base = ReadyPointer(word(index), word(AddU32(index, ConstU32(1))));
        }
        const auto mapped = module_.OpLogicalAnd(b1, in_window,
            module_.OpINotEqual(b1, base, ConstU64(0)));
        const auto offset = module_.OpBitwiseAnd(u64_type, relative,
            ConstU64(((u64{1} << ready_->page_shift) - 1) & ~u64{3}));
        const auto zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
        const auto safe =
            module_.OpSelect(u64_type, mapped, module_.OpIAdd(u64_type, base, offset), zero);
        const auto loaded = ReadyBdaLoad(u32_type, safe, 4u);
        // BB_V2_READY_COST=nophys: the walk stays live (its base is the result) and the
        // physical load has no user, so the driver drops it.
        module_.OpReturnValue(ready_->cost == 2
                                  ? module_.OpUConvert(u32_type, base)
                                  : module_.OpSelect(u32_type, mapped, loaded, ConstU32(0)));
        module_.OpFunctionEnd();
    }

    const bool vec_reader = ready_->ReadsRealData() &&
        (ready_->srt_direct || ((ready_->typed_fast || ready_->flat_roots) && NeedsReadyTyped()));
    if (vec_reader) {
        // ready_read_vec16(address): one 16-byte physical read at a 16-byte-aligned guest
        // address. A 16-byte aligned chunk never crosses a page, so one walk covers the whole
        // vector; the caller emits one call per chunk of a run of SRT words.
        const auto vec4_type = Vec(u32_type, 4);
        const auto vec_fn_type = module_.TypeFunction(vec4_type, u64_type);
        ready_read_vec_fn_ =
            module_.OpFunction(vec4_type, spv::FunctionControlMask::MaskNone, vec_fn_type);
        module_.Name(ready_read_vec_fn_, "ready_read_vec16");
        const auto vec_address = module_.OpFunctionParameter(u64_type);
        module_.AddLabel(module_.OpLabel());
        const auto vec_relative =
            module_.OpISub(u64_type, vec_address, ConstU64(Shader::PageTableBase));
        const auto vec_in_window =
            module_.OpULessThan(b1, vec_relative, ConstU64(Shader::PageTableSpan));
        const auto vec_page = module_.OpSelect(u64_type, vec_in_window,
            module_.OpShiftRightLogical(u64_type, vec_relative, ConstU64(ready_->page_shift)),
            ConstU64(0));
        Sirit::Id vec_base{};
        if (page_cache) {
            vec_base = module_.OpLoad(u64_type, module_.OpAccessChain(
                Ptr(storage, u64_type), pt, ConstU32(0), module_.OpUConvert(u32_type, vec_page)));
        } else {
            const auto vec_index =
                module_.OpIMul(u32_type, module_.OpUConvert(u32_type, vec_page), ConstU32(2));
            const auto vec_word = [&](Sirit::Id i) {
                return module_.OpLoad(u32_type,
                    module_.OpAccessChain(Ptr(storage, u32_type), pt, ConstU32(0), i));
            };
            vec_base = ReadyPointer(vec_word(vec_index),
                                    vec_word(AddU32(vec_index, ConstU32(1))));
        }
        const auto vec_mapped = module_.OpLogicalAnd(b1, vec_in_window,
            module_.OpINotEqual(b1, vec_base, ConstU64(0)));
        const auto vec_offset = module_.OpBitwiseAnd(u64_type, vec_relative,
            ConstU64(((u64{1} << ready_->page_shift) - 1) & ~u64{15}));
        const auto vec_zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
        const auto vec_safe = module_.OpSelect(u64_type, vec_mapped,
            module_.OpIAdd(u64_type, vec_base, vec_offset), vec_zero);
        const auto vec_loaded = ReadyBdaLoad(vec4_type, vec_safe, 16u);
        // OpSelect of a vector result needs a vector condition: select per component.
        std::array<Sirit::Id, 4> vec_components{};
        for (u32 i = 0; i < 4; ++i) {
            vec_components[i] = module_.OpSelect(
                u32_type, vec_mapped, module_.OpCompositeExtract(u32_type, vec_loaded, i),
                ConstU32(0));
        }
        module_.OpReturnValue(module_.OpCompositeConstruct(vec4_type, vec_components[0],
                                                           vec_components[1], vec_components[2],
                                                           vec_components[3]));
        module_.OpFunctionEnd();
    }

    if (page_cache) {
        // ready_page_base(address): the page's device address, 0 when the address is outside the
        // window or the page is not mapped. The caller keeps it in the entry block's cache.
        const auto base_type = module_.TypeFunction(u64_type, u64_type);
        ready_page_base_fn_ =
            module_.OpFunction(u64_type, spv::FunctionControlMask::MaskNone, base_type);
        module_.Name(ready_page_base_fn_, "ready_page_base");
        const auto cache_address = module_.OpFunctionParameter(u64_type);
        module_.AddLabel(module_.OpLabel());
        const auto cache_relative =
            module_.OpISub(u64_type, cache_address, ConstU64(Shader::PageTableBase));
        const auto cache_in_window =
            module_.OpULessThan(b1, cache_relative, ConstU64(Shader::PageTableSpan));
        const auto cache_page = module_.OpSelect(u64_type, cache_in_window,
            module_.OpShiftRightLogical(u64_type, cache_relative,
                                        ConstU64(ready_->page_shift)),
            ConstU64(0));
        const auto cache_base = module_.OpLoad(
            u64_type, module_.OpAccessChain(Ptr(storage, u64_type), pt, ConstU32(0),
                                            module_.OpUConvert(u32_type, cache_page)));
        module_.OpReturnValue(module_.OpSelect(u64_type,
            module_.OpLogicalAnd(b1, cache_in_window,
                                 module_.OpINotEqual(b1, cache_base, ConstU64(0))),
            cache_base, ConstU64(0)));
        module_.OpFunctionEnd();
    }

    bool has_images = false;
    bool has_samplers = false;
    if (ready_->allow_images) {
        for (const auto& resource : plan_.resources) {
            has_images |= resource.kind == Plan::ResourceKind::Image;
            has_samplers |= resource.kind == Plan::ResourceKind::Sampler;
        }
    }
    // BB_V2_READY_FLAT_ROOTS verify still reports through the control block even without a T#/S#.
    const bool flat_verify = ready_->flat_roots && ready_->verify;
    if (!has_images && !has_samplers && !flat_verify) {
        return;
    }

    ready_control_var_ = module_.AddGlobalVariable(Ptr(storage, BufferStruct()), storage);
    module_.Name(ready_control_var_, "ready_control");
    module_.Decorate(ready_control_var_, spv::Decoration::DescriptorSet,
                     Shader::AbiV2::ReadySet);
    module_.Decorate(ready_control_var_, spv::Decoration::Binding,
                     Shader::AbiV2::ReadyControlBinding);
    if (!ready_->verify && !ready_->index_prologue) {
        module_.Decorate(ready_control_var_, spv::Decoration::Coherent);
    }

    const auto emit_lookup_fn = [&](const char* name, Sirit::Id table_var, u32 dword_count,
                                    bool check_null, u32 ways, u32 entry_dwords, bool is_sampler,
                                    u32 miss_kind) -> Sirit::Id {
        std::vector<Sirit::Id> param_types(dword_count + 1, u32_type);
        const auto fn_type = module_.TypeFunction(u32_type, param_types);
        const auto fn = module_.OpFunction(u32_type, spv::FunctionControlMask::MaskNone, fn_type);
        module_.Name(fn, name);
        std::vector<Sirit::Id> params(dword_count);
        for (u32 i = 0; i < dword_count; ++i) {
            params[i] = module_.OpFunctionParameter(u32_type);
        }
        const auto spec_param = module_.OpFunctionParameter(u32_type);
        module_.AddLabel(module_.OpLabel());
        if (ready_->cost == 3) {
            // BB_V2_READY_COST=nohash: no table load and no way loop; every lookup is index 0
            // (the bindless null image/sampler), so the sample cost stays but its source is fixed.
            module_.OpReturnValue(ConstU32(0));
            module_.OpFunctionEnd();
            return fn;
        }

        const auto fn_u32_ptr = Ptr(spv::StorageClass::Function, u32_type);
        const auto fn_bool_ptr = Ptr(spv::StorageClass::Function, b1);
        const auto way_var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
        const auto found_var = module_.AddLocalVariable(fn_bool_ptr, spv::StorageClass::Function);
        const auto result_var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
        module_.OpStore(way_var, ConstU32(0));
        module_.OpStore(found_var, ConstBool(false));
        module_.OpStore(result_var, ConstU32(0));

        const auto after_lookup = module_.OpLabel();
        if (check_null) {
            const auto zero_base = module_.OpLogicalAnd(
                b1, module_.OpIEqual(b1, params[0], ConstU32(0)),
                module_.OpIEqual(b1, module_.OpBitwiseAnd(u32_type, params[1], ConstU32(0x3Fu)),
                                 ConstU32(0)));
            const auto dfmt_zero = module_.OpIEqual(
                b1, module_.OpBitFieldUExtract(u32_type, params[1], ConstU32(20), ConstU32(6)),
                ConstU32(0));
            const auto type_bad = module_.OpIEqual(
                b1, module_.OpBitwiseAnd(u32_type, params[3], ConstU32(0x80000000u)),
                ConstU32(0));
            const auto is_null = module_.OpLogicalOr(
                b1, zero_base, module_.OpLogicalOr(b1, dfmt_zero, type_bad));
            const auto non_null_lbl = module_.OpLabel();
            const auto not_null = module_.OpLogicalNot(b1, is_null);
            module_.OpSelectionMerge(after_lookup, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(not_null, non_null_lbl, after_lookup);
            module_.AddLabel(non_null_lbl);
        }

        const auto load_buf = [&](Sirit::Id var, Sirit::Id idx) {
            return module_.OpLoad(
                u32_type, module_.OpAccessChain(Ptr(storage, u32_type), var, ConstU32(0), idx));
        };
        const auto hash_step = [&](Sirit::Id h, Sirit::Id w) {
            h = module_.OpBitwiseXor(u32_type, h, w);
            h = module_.OpIMul(u32_type, h, ConstU32(0x9E3779B1u));
            return module_.OpBitwiseXor(
                u32_type, h, module_.OpShiftRightLogical(u32_type, h, ConstU32(16)));
        };

        Sirit::Id hash = ConstU32(0x811C9DC5u);
        for (u32 i = 0; i < dword_count; ++i) {
            hash = hash_step(hash, params[i]);
        }
        hash = hash_step(hash, spec_param);

        const auto ctrl_epoch = ReadyPushWord(10);
        const auto packed_masks = ReadyPushWord(11);
        const auto set_mask =
            is_sampler ? module_.OpShiftRightLogical(u32_type, packed_masks, ConstU32(16))
                       : module_.OpBitwiseAnd(u32_type, packed_masks, ConstU32(0xFFFFu));
        const auto bucket = module_.OpBitwiseAnd(u32_type, hash, set_mask);
        const auto set_base = module_.OpIMul(u32_type, bucket, ConstU32(ways * entry_dwords));

        const auto loop_hdr = module_.OpLabel();
        const auto loop_body = module_.OpLabel();
        const auto loop_cont = module_.OpLabel();
        const auto loop_merge = module_.OpLabel();
        module_.OpBranch(loop_hdr);

        module_.AddLabel(loop_hdr);
        const auto way = module_.OpLoad(u32_type, way_var);
        const auto found = module_.OpLoad(b1, found_var);
        const auto loop_cond = module_.OpLogicalAnd(
            b1, module_.OpULessThan(b1, way, ConstU32(ways)), module_.OpLogicalNot(b1, found));
        module_.OpLoopMerge(loop_merge, loop_cont, spv::LoopControlMask::MaskNone);
        module_.OpBranchConditional(loop_cond, loop_body, loop_merge);

        module_.AddLabel(loop_body);
        const auto base =
            module_.OpIAdd(u32_type, set_base, module_.OpIMul(u32_type, way, ConstU32(entry_dwords)));
        const auto entry_spec =
            load_buf(table_var, module_.OpIAdd(u32_type, base, ConstU32(dword_count + 0)));
        const auto flags =
            load_buf(table_var, module_.OpIAdd(u32_type, base, ConstU32(dword_count + 2)));
        const auto entry_epoch =
            load_buf(table_var, module_.OpIAdd(u32_type, base, ConstU32(dword_count + 3)));

        Sirit::Id diff = module_.OpBitwiseXor(u32_type, entry_spec, spec_param);
        diff = module_.OpBitwiseOr(u32_type, diff,
                                   module_.OpBitwiseXor(u32_type, entry_epoch, ctrl_epoch));
        for (u32 i = 0; i < dword_count; ++i) {
            const auto w = load_buf(table_var, module_.OpIAdd(u32_type, base, ConstU32(i)));
            diff = module_.OpBitwiseOr(u32_type, diff, module_.OpBitwiseXor(u32_type, w, params[i]));
        }
        const auto alive = module_.OpINotEqual(
            b1,
            module_.OpBitwiseAnd(u32_type, flags, ConstU32(Shader::AbiV2::ReadyEntryValid)),
            ConstU32(0));
        const auto hit = module_.OpLogicalAnd(b1, alive, module_.OpIEqual(b1, diff, ConstU32(0)));

        const auto hit_then = module_.OpLabel();
        const auto hit_merge = module_.OpLabel();
        module_.OpSelectionMerge(hit_merge, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(hit, hit_then, hit_merge);

        module_.AddLabel(hit_then);
        const auto bindless_idx =
            load_buf(table_var, module_.OpIAdd(u32_type, base, ConstU32(dword_count + 1)));
        module_.OpStore(result_var, bindless_idx);
        module_.OpStore(found_var, ConstBool(true));
        module_.OpBranch(hit_merge);

        module_.AddLabel(hit_merge);
        module_.OpBranch(loop_cont);

        module_.AddLabel(loop_cont);
        module_.OpStore(way_var, module_.OpIAdd(u32_type, module_.OpLoad(u32_type, way_var),
                                                ConstU32(1)));
        module_.OpBranch(loop_hdr);

        module_.AddLabel(loop_merge);
        if (ready_->verify) {
            const auto missed = module_.OpLogicalNot(b1, module_.OpLoad(b1, found_var));
            const auto miss_then = module_.OpLabel();
            const auto miss_merge = module_.OpLabel();
            module_.OpSelectionMerge(miss_merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(missed, miss_then, miss_merge);

            module_.AddLabel(miss_then);
            const auto miss_ptr = module_.OpAccessChain(Ptr(storage, u32_type), ready_control_var_,
                                                        ConstU32(0), ConstU32(0));
            const auto old = module_.OpAtomicIAdd(
                u32_type, miss_ptr, ConstU32(u32(spv::Scope::Device)),
                ConstU32(u32(spv::MemorySemanticsMask::MaskNone)), ConstU32(1));
            const auto first_then = module_.OpLabel();
            const auto first_merge = module_.OpLabel();
            const auto is_first = module_.OpIEqual(b1, old, ConstU32(0));
            module_.OpSelectionMerge(first_merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(is_first, first_then, first_merge);

            module_.AddLabel(first_then);
            const auto store_ctrl = [&](u32 word_idx, Sirit::Id val) {
                module_.OpStore(module_.OpAccessChain(Ptr(storage, u32_type), ready_control_var_,
                                                      ConstU32(0), ConstU32(word_idx)),
                                val);
            };
            store_ctrl(1, ConstU32(miss_kind));
            store_ctrl(2, params[0]);
            store_ctrl(3, params[1]);
            store_ctrl(4, spec_param);
            store_ctrl(12, ctrl_epoch);
            store_ctrl(13, params[2]);
            store_ctrl(14, params[3]);
            module_.OpBranch(first_merge);

            module_.AddLabel(first_merge);
            module_.OpBranch(miss_merge);

            module_.AddLabel(miss_merge);
        }

        if (check_null) {
            module_.OpBranch(after_lookup);
            module_.AddLabel(after_lookup);
        }
        module_.OpReturnValue(module_.OpLoad(u32_type, result_var));
        module_.OpFunctionEnd();
        return fn;
    };

    bool need_image_lookup = has_images;
    bool need_sampler_lookup = has_samplers;
    if (ready_->index_only && !ready_->verify && ready_->tsharp_index) {
        u32 img_count = 0;
        u32 smp_count = 0;
        for (const Plan::Resource& res : plan_.resources) {
            if (res.kind == Plan::ResourceKind::Image) {
                ++img_count;
            } else if (res.kind == Plan::ResourceKind::Sampler) {
                ++smp_count;
            }
        }
        need_image_lookup = img_count > Shader::AbiV2::ReadyIndexPerStage;
        need_sampler_lookup = smp_count > Shader::AbiV2::ReadyIndexPerStage;
        if (!need_image_lookup || !need_sampler_lookup) {
            for (const Ir::Block& block : program_.blocks) {
                for (const Ir::Inst& inst : block.insts) {
                    if (!Ir::IsMemoryOp(inst.op) || inst.imm >= program_.mem.size()) {
                        continue;
                    }
                    const Ir::MemInfo& mem = program_.mem[inst.imm];
                    if (mem.kind != Ir::MemKind::ImageSample &&
                        mem.kind != Ir::MemKind::ImageGather &&
                        mem.kind != Ir::MemKind::ImageLoad &&
                        mem.kind != Ir::MemKind::ImageQuery) {
                        continue;
                    }
                    if (!need_image_lookup && mem.resource_arg != Ir::NoArg &&
                        !ReadySharpUniform(inst, mem, false)) {
                        need_image_lookup = true;
                    }
                    if (!need_sampler_lookup && mem.sampler_arg != Ir::NoArg &&
                        !ReadySharpUniform(inst, mem, true)) {
                        need_sampler_lookup = true;
                    }
                }
            }
        }
    }

    if (has_images && need_image_lookup) {
        ready_image_table_var_ = module_.AddGlobalVariable(Ptr(storage, BufferStruct()), storage);
        module_.Name(ready_image_table_var_, "ready_image_table");
        module_.Decorate(ready_image_table_var_, spv::Decoration::DescriptorSet,
                         Shader::AbiV2::ReadySet);
        module_.Decorate(ready_image_table_var_, spv::Decoration::Binding,
                         Shader::AbiV2::ReadyImageTableBinding);
        module_.Decorate(ready_image_table_var_, spv::Decoration::NonWritable);
        ready_lookup_image_fn_ = emit_lookup_fn(
            "ready_lookup_image", ready_image_table_var_, 8, true, Shader::AbiV2::ReadyImageWays,
            Shader::AbiV2::ReadyImageEntryDwords, false, Shader::AbiV2::ReadyMissImage);
    }

    if (has_samplers && need_sampler_lookup) {
        ready_sampler_table_var_ =
            module_.AddGlobalVariable(Ptr(storage, BufferStruct()), storage);
        module_.Name(ready_sampler_table_var_, "ready_sampler_table");
        module_.Decorate(ready_sampler_table_var_, spv::Decoration::DescriptorSet,
                         Shader::AbiV2::ReadySet);
        module_.Decorate(ready_sampler_table_var_, spv::Decoration::Binding,
                         Shader::AbiV2::ReadySamplerTableBinding);
        module_.Decorate(ready_sampler_table_var_, spv::Decoration::NonWritable);
        ready_lookup_sampler_fn_ = emit_lookup_fn(
            "ready_lookup_sampler", ready_sampler_table_var_, 4, false,
            Shader::AbiV2::ReadySamplerWays, Shader::AbiV2::ReadySamplerEntryDwords, true,
            Shader::AbiV2::ReadyMissSampler);
    }
}

void Builder::DeclareReadyCache() {
    if (ready_ == nullptr || !ready_->page_cache || ready_->cost != 0) {
        return;
    }
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto fn = spv::StorageClass::Function;
    ready_cache_page_var_ = module_.AddLocalVariable(Ptr(fn, u32_type), fn);
    module_.Name(ready_cache_page_var_, "ready_cache_page");
    ready_cache_base_var_ = module_.AddLocalVariable(Ptr(fn, u64_type), fn);
    module_.Name(ready_cache_base_var_, "ready_cache_base");
    if (ready_->one_walk) {
        // Declared here with the other Function OpVariables: the spill selection writes the
        // answer on both arms and the merge reads it back.
        ready_read_result_var_ = module_.AddLocalVariable(Ptr(fn, u32_type), fn);
        module_.Name(ready_read_result_var_, "ready_read_result");
    }
    // No in-window page id equals the sentinel (CheckReady admits shift >= 12 and Span is 1<<36,
    // so a page id is below 1<<24), so the first read always takes the walk; a hit only ever
    // carries a mapped base.
    module_.OpStore(ready_cache_page_var_, ConstU32(0xFFFFFFFFu));
    module_.OpStore(ready_cache_base_var_, ConstU64(0));
}

void Builder::DeclareReadyWide() {
    if (ready_ == nullptr || !ready_->srt_direct || !ready_->ReadsRealData()) {
        return;
    }
    // Function OpVariables must be the first instructions of the first block: one scratch set
    // shared by every wide read (each read fills and drains it before the next one runs).
    const auto u32_ptr = Ptr(spv::StorageClass::Function, T(Basic::U32));
    for (auto& var : ready_wide_vars_) {
        var = module_.AddLocalVariable(u32_ptr, spv::StorageClass::Function);
        module_.Name(var, "ready_wide_word");
    }
}

Sirit::Id Builder::ReadyPageBase(Sirit::Id address, Sirit::Id page, Sirit::Id cached) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto same = module_.OpIEqual(b1, page, cached);
    const auto miss_cond = module_.OpLogicalNot(b1, same);
    const auto miss_then = module_.OpLabel();
    const auto miss_merge = module_.OpLabel();
    module_.OpSelectionMerge(miss_merge, spv::SelectionControlMask::MaskNone);
    module_.OpBranchConditional(miss_cond, miss_then, miss_merge);
    module_.AddLabel(miss_then);
    // The walk runs only on a miss, so a hit costs no page-table load at all.
    const auto walk = module_.OpFunctionCall(u64_type, ready_page_base_fn_, address);
    const auto mapped = module_.OpINotEqual(b1, walk, ConstU64(0));
    module_.OpStore(ready_cache_page_var_,
                    module_.OpSelect(u32_type, mapped, page, ConstU32(0xFFFFFFFFu)));
    module_.OpStore(ready_cache_base_var_, walk);
    module_.OpBranch(miss_merge);
    // AddLabel, not module_.AddLabel: the merge ends the block's straight-line code, so the
    // memoized lane tests must not survive it.
    AddLabel(miss_merge);
    // The check splits the IR block in two: an edge that named this block now leaves from the
    // merge label, so a phi or split merge that takes the block as a predecessor must name that
    // label (spirv_control.cpp: BlockExit; BeginStoreGuard keeps the same record). Without it a
    // guest read in a selection arm left the join's OpPhi naming the arm's first label, and the
    // whole module was refused as invalid.
    if (current_block_ < block_exit_labels_.size()) {
        block_exit_labels_[current_block_] = miss_merge;
    }
    // A hit leaves the cache untouched and returns its base; a miss just stored the walk's
    // answer (0 for an unmapped page, which the caller turns into a zero read).
    return module_.OpLoad(u64_type, ready_cache_base_var_);
}

Sirit::Id Builder::ReadyCachedBase(Sirit::Id address, Sirit::Id relative) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    if (relative.value == 0) {
        relative = module_.OpISub(u64_type, address, ConstU64(Shader::PageTableBase));
    }
    const auto in_window = module_.OpULessThan(b1, relative, ConstU64(Shader::PageTableSpan));
    const auto page = module_.OpSelect(u32_type, in_window,
        module_.OpUConvert(u32_type,
                           module_.OpShiftRightLogical(u64_type, relative,
                                                       ConstU64(ready_->page_shift))),
        ConstU32(0xFFFFFFFFu));
    return ReadyPageBase(address, page,
                         module_.OpLoad(u32_type, ready_cache_page_var_));
}

Sirit::Id Builder::ReadyWordAt(Sirit::Id base, Sirit::Id address, Sirit::Id relative) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    if (relative.value == 0) {
        relative = module_.OpISub(u64_type, address, ConstU64(Shader::PageTableBase));
    }
    const auto mapped = module_.OpINotEqual(b1, base, ConstU64(0));
    const auto offset = module_.OpBitwiseAnd(u64_type, relative,
        ConstU64(((u64{1} << ready_->page_shift) - 1) & ~u64{3}));
    const auto zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
    const auto safe = module_.OpSelect(u64_type, mapped,
        module_.OpIAdd(u64_type, base, offset), zero);
    const auto loaded = ReadyBdaLoad(u32_type, safe, 4u);
    return NoteType(module_.OpSelect(u32_type, mapped, loaded, ConstU32(0)), u32_type);
}

Sirit::Id Builder::ReadyCachedWord(Sirit::Id address) {
    // Share the one address conversion between the page select and the offset: without the flag
    // this is the pre-one-walk module, instruction for instruction.
    const auto relative = module_.OpISub(T(Basic::U64), address, ConstU64(Shader::PageTableBase));
    return ReadyWordAt(ReadyCachedBase(address, relative), address, relative);
}

Sirit::Id Builder::CombineDwords(Sirit::Id low, Sirit::Id high, Sirit::Id shift) {
    const auto combined = module_.OpShiftRightLogical(
        T(Basic::U64), ReadyPointer(low, high), module_.OpUConvert(T(Basic::U64), shift));
    return module_.OpUConvert(T(Basic::U32), combined);
}

Sirit::Id Builder::ReadyRead(Sirit::Id address, u32 bytes, bool uniform) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    if (ready_->cost == 1) {
        return ConstU32(0);
    }
    if (uniform) {
        address = ReadyUniform(address);
    }
    const bool cached = ready_->page_cache && ready_->cost == 0;
    // The one-walk read takes both dwords through the cached base, so it exists only there.
    const bool one_walk = cached && ready_->one_walk && bytes <= 4 &&
                          ready_read_result_var_.value != 0;
    const auto aligned = module_.OpBitwiseAnd(u64_type, address, ConstU64(~u64{3}));
    Sirit::Id base{};
    Sirit::Id low{};
    if (one_walk) {
        // One address conversion feeds both the page select and the offset of the low dword.
        const auto relative =
            module_.OpISub(u64_type, aligned, ConstU64(Shader::PageTableBase));
        base = ReadyCachedBase(aligned, relative);
        low = ReadyWordAt(base, aligned, relative);
    } else {
        low = cached ? ReadyCachedWord(aligned)
                     : module_.OpFunctionCall(u32_type, ready_read_fn_, aligned);
    }
    const auto byte = module_.OpBitwiseAnd(u32_type, module_.OpUConvert(u32_type, address), ConstU32(3));
    const auto shift = MulU32(byte, ConstU32(8));
    auto result = module_.OpShiftRightLogical(u32_type, low, shift);
    if (bytes > 1 && one_walk) {
        // BB_V2_READY_ONE_WALK: the second dword exists only when the requested bytes spill past
        // the aligned dword (a 4-byte read at a 4-byte-aligned address is one load). A read that
        // stays inside its page takes it through the base resolved above; only a read crossing
        // the page boundary translates the next page again.
        const auto spills = module_.OpUGreaterThan(T(Basic::Bool), byte, ConstU32(4u - bytes));
        const auto spill_label = module_.OpLabel();
        const auto merge_label = module_.OpLabel();
        module_.OpStore(ready_read_result_var_, result);
        module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(spills, spill_label, merge_label);
        module_.AddLabel(spill_label);
        const auto next = module_.OpIAdd(u64_type, aligned, ConstU64(4));
        const auto relative =
            module_.OpISub(u64_type, address, ConstU64(Shader::PageTableBase));
        const auto page_offset = module_.OpBitwiseAnd(
            u64_type, relative, ConstU64((u64{1} << ready_->page_shift) - 1));
        const auto in_page = module_.OpULessThanEqual(
            T(Basic::Bool), module_.OpIAdd(u64_type, page_offset, ConstU64(bytes)),
            ConstU64(u64{1} << ready_->page_shift));
        const auto same_label = module_.OpLabel();
        const auto next_label = module_.OpLabel();
        const auto high_merge = module_.OpLabel();
        module_.OpSelectionMerge(high_merge, spv::SelectionControlMask::MaskNone);
        module_.OpBranchConditional(in_page, same_label, next_label);
        module_.AddLabel(same_label);
        module_.OpStore(ready_read_result_var_,
                        CombineDwords(low, ReadyWordAt(base, next), shift));
        module_.OpBranch(high_merge);
        module_.AddLabel(next_label);
        module_.OpStore(ready_read_result_var_, CombineDwords(low, ReadyCachedWord(next), shift));
        module_.OpBranch(high_merge);
        AddLabel(high_merge);
        module_.OpBranch(merge_label);
        AddLabel(merge_label);
        result = module_.OpLoad(u32_type, ready_read_result_var_);
        // The selection split the IR block: an edge that named this block leaves from the merge.
        if (current_block_ < block_exit_labels_.size()) {
            block_exit_labels_[current_block_] = merge_label;
        }
    } else if (bytes > 1) {
        // The second aligned access translates its own page, so an unaligned read crossing a
        // page boundary never assumes physically contiguous guest pages.
        const auto next = module_.OpIAdd(u64_type, aligned, ConstU64(4));
        const auto high = cached ? ReadyCachedWord(next)
                                 : module_.OpFunctionCall(u32_type, ready_read_fn_, next);
        result = CombineDwords(low, high, shift);
    }
    if (bytes < 4) {
        result = module_.OpBitwiseAnd(u32_type, result, ConstU32((1u << (bytes * 8u)) - 1));
    }
    return NoteType(uniform ? ReadyUniform(result) : result, u32_type);
}

Sirit::Id Builder::ReadyReadVec(Sirit::Id address, bool uniform) {
    if (uniform) {
        address = ReadyUniform(address);
    }
    return module_.OpFunctionCall(Vec(T(Basic::U32), 4), ready_read_vec_fn_, address);
}

std::array<Sirit::Id, 4> Builder::ReadyReadSharpWords(Sirit::Id table, u32 dword_offset) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    std::array<Sirit::Id, 4> words{};
    if (ready_read_vec_fn_.value == 0) {
        // The wide reader is not part of this module (no typed/flat reader): keep the per-word
        // reader so the descriptor still resolves.
        for (u32 i = 0; i < 4; ++i) {
            words[i] = module_.OpFunctionCall(
                u32_type, ready_read_fn_,
                module_.OpIAdd(u64_type, table, ConstU64(u64(dword_offset) * 4 + i * 4)));
        }
        return words;
    }
    const bool uniform = ready_ != nullptr && ready_->uniform_reads;
    const auto address = module_.OpIAdd(u64_type, table, ConstU64(u64(dword_offset) * 4));
    const auto aligned = module_.OpBitwiseAnd(u64_type, address, ConstU64(~u64{15}));
    const auto low = module_.OpUConvert(
        u32_type, module_.OpBitwiseAnd(u64_type, address, ConstU64(15)));
    const auto q = module_.OpShiftRightLogical(u32_type, low, ConstU32(2));
    const auto shift = module_.OpShiftLeftLogical(
        u32_type, module_.OpBitwiseAnd(u32_type, low, ConstU32(3)), ConstU32(3));
    const auto aligned_bits = module_.OpIEqual(b1, shift, ConstU32(0));
    const auto back = module_.OpBitwiseAnd(
        u32_type, module_.OpISub(u32_type, ConstU32(32), shift), ConstU32(31));
    const auto vec0 = ReadyReadVec(aligned, uniform);
    const auto vec1 = ReadyReadVec(module_.OpIAdd(u64_type, aligned, ConstU64(16)), uniform);
    std::array<Sirit::Id, 8> window{};
    for (u32 k = 0; k < 4; ++k) {
        window[k] = module_.OpCompositeExtract(u32_type, vec0, k);
        window[4 + k] = module_.OpCompositeExtract(u32_type, vec1, k);
    }
    const auto pick = [&](u32 k) {
        Sirit::Id value = window[k];
        for (u32 j = 1; j < 4; ++j) {
            value = module_.OpSelect(u32_type, module_.OpIEqual(b1, q, ConstU32(j)),
                                     window[k + j], value);
        }
        return value;
    };
    for (u32 i = 0; i < 4; ++i) {
        const auto lo = pick(i);
        const auto hi = pick(i + 1);
        const auto joined = module_.OpBitwiseOr(
            u32_type, module_.OpShiftRightLogical(u32_type, lo, shift),
            module_.OpShiftLeftLogical(u32_type, hi, back));
        words[i] = module_.OpSelect(u32_type, aligned_bits, lo, joined);
        if (uniform) {
            words[i] = ReadyUniform(words[i]);
        }
    }
    return words;
}

std::array<Sirit::Id, 8> Builder::ReadyReadWide(Sirit::Id address, u32 words, bool uniform) {
    std::array<Sirit::Id, 8> out{};
    if (ready_wide_vars_[0].value == 0) {
        return out;
    }
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto& vars = ready_wide_vars_;
    if (uniform) {
        address = ReadyUniform(address);
    }
    const auto aligned = module_.OpBitwiseAnd(u64_type, address, ConstU64(~u64{15}));
    const auto is_aligned = module_.OpIEqual(
        b1, module_.OpBitwiseAnd(u64_type, address, ConstU64(15)), ConstU64(0));
    const auto fast = module_.OpLabel();
    const auto slow = module_.OpLabel();
    const auto merge = module_.OpLabel();
    module_.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
    module_.OpBranchConditional(is_aligned, fast, slow);
    module_.AddLabel(fast);
    // 16-byte aligned chunks: one walk and one uvec4 load each, never crossing a page. The
    // address was masked to 16 bytes, so the run may need one chunk more than words/4.
    for (u32 chunk = 0; chunk * 4 < words; ++chunk) {
        const auto vec = ReadyReadVec(module_.OpIAdd(u64_type, aligned, ConstU64(u64(chunk) * 16)));
        for (u32 k = 0; k < 4 && chunk * 4 + k < words; ++k) {
            auto word = module_.OpCompositeExtract(u32_type, vec, k);
            if (uniform) {
                word = ReadyUniform(word);
            }
            module_.OpStore(vars[chunk * 4 + k], word);
        }
    }
    module_.OpBranch(merge);
    module_.AddLabel(slow);
    for (u32 i = 0; i < words; ++i) {
        // The per-word reader keeps its own alignment handling and page cache: an SRT address
        // that is not 16-aligned may still not be dword-aligned.
        module_.OpStore(vars[i], ReadyRead(module_.OpIAdd(u64_type, address, ConstU64(u64(i) * 4)),
                                          4, uniform));
    }
    module_.OpBranch(merge);
    AddLabel(merge);
    // The selection ends the block's straight-line code: an edge that named this block now
    // leaves from the merge label (the same record ReadyPageBase keeps).
    if (current_block_ < block_exit_labels_.size()) {
        block_exit_labels_[current_block_] = merge;
    }
    for (u32 i = 0; i < words; ++i) {
        out[i] = NoteType(module_.OpLoad(u32_type, vars[i]), u32_type);
    }
    return out;
}

std::array<Sirit::Id, 8> Builder::ReadySrtWords(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                                Sirit::Id offset, u32 words, bool uniform) {
    std::array<Sirit::Id, 8> out{};
    const auto inst_args = program_.Args(inst);
    if (ready_read_vec_fn_.value == 0 || words < 2 || words > 8 ||
        mem.kind != Ir::MemKind::ScalarLoad || mem.resource_arg != Ir::NoArg ||
        mem.address_arg == Ir::NoArg || mem.address_arg >= inst_args.size()) {
        return out;
    }
    const auto u64_type = T(Basic::U64);
    const auto base = module_.OpBitwiseAnd(u64_type, AsU64(Value(inst_args[mem.address_arg])),
                                          ConstU64(0xFFFFFFFFFFFFull));
    const auto address = module_.OpIAdd(u64_type, base, module_.OpUConvert(u64_type, offset));
    // BB_V2_READY_FLAT_ROOTS: a root SRT's run comes from the CPU-resolved device address. The
    // admission keeps the byte offset constant (RootSpans) and bounds the run by the root's
    // resolved span, so the flat arm reads exactly bytes the CPU resolved.
    if (ready_ != nullptr && ready_->flat_roots) {
        u32 offset_bits = 0;
        if (WordConstant(offset, offset_bits) && (offset_bits & 3u) == 0) {
            const int root = ReadyRootIndex(inst, mem);
            if (root >= 0) {
                return ReadyRootWords(u32(root), offset_bits, words, address, uniform);
            }
            if (ready_->nested_srt) {
                const int nested = ReadyNestedSrtIndex(inst, mem);
                if (nested >= 0) {
                    return ReadyNestedWords(u32(nested), offset_bits, words, address, uniform);
                }
            }
        }
    }
    return ReadyReadWide(address, words, uniform);
}

Sirit::Id Builder::ReadyLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                            Sirit::Id offset, u32 bytes) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto inst_args = program_.Args(inst);
    // A GCN scalar load's address and value are wave uniform. The descriptor-driven branch
    // below keeps the same rule: a traced V# and its soffset are scalar operands too.
    const bool uniform = mem.kind == Ir::MemKind::ScalarLoad;
    if (mem.kind == Ir::MemKind::ScalarLoad && mem.resource_arg == Ir::NoArg) {
        if (mem.address_arg == Ir::NoArg || mem.address_arg >= inst_args.size()) {
            Fail("ready_address", "S_LOAD has no address");
            return ConstU32(0);
        }
        const auto base = module_.OpBitwiseAnd(u64_type, AsU64(Value(inst_args[mem.address_arg])),
                                              ConstU64(0xFFFFFFFFFFFFull));
        const auto address =
            module_.OpIAdd(u64_type, base, module_.OpUConvert(u64_type, offset));
        // BB_V2_READY_FLAT_ROOTS: the scalar root read goes to the CPU-resolved device address
        // when its byte offset is 4-byte aligned (constant for an admitted root read).
        if (ready_->flat_roots && bytes == 4) {
            u32 offset_bits = 0;
            if (WordConstant(offset, offset_bits) && (offset_bits & 3u) == 0) {
                const int root = ReadyRootIndex(inst, mem);
                if (root >= 0) {
                    return ReadyRootWord(u32(root), offset_bits, address, uniform);
                }
                if (ready_->nested_srt) {
                    const int nested = ReadyNestedSrtIndex(inst, mem);
                    if (nested >= 0) {
                        return ReadyNestedWord(u32(nested), offset_bits, address, uniform);
                    }
                }
            }
        }
        return ReadyRead(address, bytes, uniform);
    }
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot == Plan::NoSlot || slot >= plan_.resources.size()) {
        Fail("ready_dynamic", "load has no V# plan slot");
        return ConstU32(0);
    }
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg + 4u > inst_args.size()) {
        Fail("ready_descriptor", "load has no four-word V# operand");
        return ConstU32(0);
    }
    // The plan identifies a resource, but its flattened provenance cannot represent a nested
    // SRT chain. The actual GCN descriptor operands already contain all SSA dereferences.
    const auto d0 = AsU32(Value(inst_args[mem.resource_arg]));
    const auto d1 = AsU32(Value(inst_args[mem.resource_arg + 1]));
    const auto records = AsU32(Value(inst_args[mem.resource_arg + 2]));
    const int flat_ordinal = (ready_->flat_roots && bytes == 4)
                                 ? ReadyBufferOrdinal(plan_.node_slots[inst.imm])
                                 : -1;
    const bool flat_only_cache = ready_->flat_only && ready_->flat_cache && flat_ordinal >= 0;
    const auto size = ready_->flat_cache
                          ? ReadyBufferSize(d1, records)
                          : [&] {
                                const auto stride = module_.OpBitFieldUExtract(
                                    u32_type, d1, ConstU32(16), ConstU32(14));
                                // Match Gcn::Buffer::GetSize, including its 32-bit multiplication semantics.
                                return module_.OpSelect(
                                    u32_type, module_.OpIEqual(T(Basic::Bool), stride, ConstU32(0)),
                                    records, module_.OpIMul(u32_type, records, stride));
                            }();
    const bool slim_flat_only =
        ready_->slim_6mrt && ready_->flat_only && !ready_->verify && flat_ordinal >= 0;
    const auto end_bytes =
        slim_flat_only
            ? Sirit::Id{}
            : module_.OpIAdd(u64_type, module_.OpUConvert(u64_type, offset), ConstU64(bytes));
    Sirit::Id in_range{};
    Sirit::Id base{};
    Sirit::Id address{};
    if (!flat_only_cache) {
        in_range = module_.OpULessThanEqual(T(Basic::Bool), end_bytes,
                                            module_.OpUConvert(u64_type, size));
        base = ReadyPointer(d0, module_.OpBitwiseAnd(u32_type, d1, ConstU32(0xFF)));
        address = module_.OpSelect(u64_type, in_range,
            module_.OpIAdd(u64_type, base, module_.OpUConvert(u64_type, offset)), ConstU64(0));
    }
    const auto slow_value = [&] {
        return module_.OpSelect(u32_type, in_range, ReadyRead(address, bytes, uniform),
                                ConstU32(0));
    };
    // BB_V2_READY_FLAT_ROOTS: a dword read whose V# the CPU resolved goes straight to the
    // device address. The flat arm runs only inside the caller's own range check and with a
    // 4-byte-aligned address, so no load can leave the V# range.
    if (flat_ordinal >= 0) {
        const int ordinal = flat_ordinal;
        if (ordinal >= 0) {
            Sirit::Id flat_max{};
            Sirit::Id flat_nonzero{};
            const auto flat = ReadyFlatBufferBda(
                u32(ordinal), d0, d1, &flat_max, ready_->flat_cache ? &flat_nonzero : nullptr);
            const auto flat_address =
                module_.OpIAdd(u64_type, flat, module_.OpUConvert(u64_type, offset));
            const auto aligned = module_.OpIEqual(
                T(Basic::Bool), module_.OpBitwiseAnd(u64_type, flat_address, ConstU64(3)),
                ConstU64(0));
            Sirit::Id bounds_ok{};
            if (slim_flat_only) {
                const auto b1 = T(Basic::Bool);
                const auto eff = module_.OpSelect(
                    u32_type, module_.OpULessThan(b1, size, flat_max), size, flat_max);
                bounds_ok = module_.OpLogicalAnd(
                    b1, module_.OpUGreaterThanEqual(b1, eff, ConstU32(bytes)),
                    module_.OpULessThanEqual(b1, offset,
                                             module_.OpISub(u32_type, eff, ConstU32(bytes))));
            } else {
                bounds_ok = ready_->flat_cache
                                ? module_.OpULessThanEqual(
                                      T(Basic::Bool), end_bytes,
                                      ReadyEffectiveSize64(size, flat_max))
                                : module_.OpLogicalAnd(
                                      T(Basic::Bool), in_range,
                                      module_.OpULessThanEqual(
                                          T(Basic::Bool), end_bytes,
                                          module_.OpUConvert(u64_type, flat_max)));
            }
            if (flat_nonzero.value == 0) {
                flat_nonzero = module_.OpINotEqual(T(Basic::Bool), flat, ConstU64(0));
            }
            const auto flat_ok = module_.OpLogicalAnd(
                T(Basic::Bool), flat_nonzero,
                module_.OpLogicalAnd(T(Basic::Bool), bounds_ok, aligned));
            const auto load_flat = [&] {
                auto value = ReadyBdaLoad(u32_type, flat_address, 4u);
                if (uniform) {
                    value = ReadyUniform(value);
                }
                return value;
            };
            if (ready_->flat_only) {
                // flat_ok already carries the sharp's range, the CPU-resolved span and
                // 4-byte alignment; a failed check reads the zero page at offset 0.
                const auto zero = ReadyZeroBda();
                const auto safe = module_.OpSelect(u64_type, flat_ok, flat_address, zero);
                auto value = ReadyBdaLoad(u32_type, safe, 4u);
                if (uniform) {
                    value = ReadyUniform(value);
                }
                return NoteType(value, u32_type);
            }
            if (ready_->verify) {
                const auto expected = slow_value();
                module_.OpStore(ready_flat_word_var_, expected);
                const auto fast = module_.OpLabel();
                const auto merge = module_.OpLabel();
                module_.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
                module_.OpBranchConditional(flat_ok, fast, merge);
                module_.AddLabel(fast);
                const auto value = load_flat();
                module_.OpStore(ready_flat_word_var_, value);
                ReadyFlatMismatch(
                    module_.OpINotEqual(T(Basic::Bool), value, expected));
                module_.OpBranch(merge);
                AddLabel(merge);
                if (current_block_ < block_exit_labels_.size()) {
                    block_exit_labels_[current_block_] = merge;
                }
                return NoteType(module_.OpLoad(u32_type, ready_flat_word_var_), u32_type);
            }
            const auto fast = module_.OpLabel();
            const auto slow = module_.OpLabel();
            const auto merge = module_.OpLabel();
            module_.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(flat_ok, fast, slow);
            module_.AddLabel(fast);
            module_.OpStore(ready_flat_word_var_, load_flat());
            module_.OpBranch(merge);
            module_.AddLabel(slow);
            module_.OpStore(ready_flat_word_var_, slow_value());
            module_.OpBranch(merge);
            AddLabel(merge);
            if (current_block_ < block_exit_labels_.size()) {
                block_exit_labels_[current_block_] = merge;
            }
            return NoteType(module_.OpLoad(u32_type, ready_flat_word_var_), u32_type);
        }
    }
    return slow_value();
}

bool Builder::ReadySharpUniform(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                bool sampler) const {
    const auto inst_args = program_.Args(inst);
    const u32 words = sampler ? 4u : 8u;
    const u32 base = sampler ? mem.sampler_arg : mem.resource_arg;
    if (base == Ir::NoArg || base + words > inst_args.size()) {
        return false;
    }
    for (u32 i = 0; i < words; ++i) {
        const u32 id = inst_args[base + i];
        if (id == Ir::NoValue || id >= program_.values.size() ||
            !program_.Value(id).uniform) {
            return false;
        }
    }
    return true;
}

Sirit::Id Builder::ReadyLoadImage(const Ir::Inst& inst, const Ir::MemInfo& mem, u32 slot,
                                  Sirit::Id image_type) {
    if (ready_control_var_.value == 0 || slot >= plan_.resources.size()) {
        Fail("ready_dynamic", "missing Ready T# table");
        return {};
    }
    const auto inst_args = program_.Args(inst);
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg + 8u > inst_args.size()) {
        Fail("ready_descriptor", "image op lacks 8-word T# operand");
        return {};
    }
    const Plan::Resource& resource = plan_.resources[slot];
    std::array<Sirit::Id, 9> args{};
    const auto sharp_arg = [&](u32 id) -> Sirit::Id {
        if (id < lazy_sharp_state_.size() && lazy_sharp_state_[id] == 3) {
            // BB_V2_READY_LAZY_SHARP: a descriptor word several images share; this arm gets its
            // own copy of the scalar load (no value crosses a branch).
            const auto value = EmitLazySharpDupValue(id);
            if (value.value != 0) {
                return AsU32(value);
            }
        }
        return AsU32(Value(id));
    };
    const auto fill_args = [&] {
        for (u32 i = 0; i < 8; ++i) {
            args[i] = sharp_arg(inst_args[mem.resource_arg + i]);
        }
    };
    const ImageSpecialization* spec = ImageSpec(resource.slot);
    args[8] = ConstU32(ReadyImageSpecKey(resource, spec));
    const bool sharp_uniform = ReadySharpUniform(inst, mem, false);
    // BB_V2_READY_TSHARP_INDEX: a picker reads this slot's pushed index and only runs the hash
    // lookup when the CPU had none. A slot without a picker (a ninth image, or the flag off)
    // keeps the lookup, so the fallback path is unchanged.
    Sirit::Id index{};
    const bool lazy = ReadyIndexPickLazy() && sharp_uniform &&
                      ready_picked_index_var_.value != 0;
    const bool index_only = ready_->index_only && !ready_->verify;
    if (lazy) {
        index = ReadyIndexPick(slot, false, {});
    }
    if (lazy && index.value != 0) {
        if (!index_only) {
            // BB_V2_READY_LAZY_SHARP: the descriptor words are read only in the fallback arm. With
            // a current CPU index the guest's S_LOADs (deferred by PrepareLazySharpLoads) never run.
            const auto b1 = T(Basic::Bool);
            const auto then_label = module_.OpLabel();
            const auto else_label = module_.OpLabel();
            const auto merge_label = module_.OpLabel();
            const auto has_index = module_.OpINotEqual(
                b1, index, ConstU32(Shader::AbiV2::ReadyNoIndex));
            module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(has_index, then_label, else_label);
            module_.AddLabel(then_label);
            module_.OpStore(ready_picked_index_var_, index);
            module_.OpBranch(merge_label);
            module_.AddLabel(else_label);
            if (ready_lookup_image_fn_.value == 0) {
                Fail("ready_dynamic", "missing Ready T# table");
                return {};
            }
            fill_args();
            module_.OpStore(ready_picked_index_var_,
                            module_.OpFunctionCall(T(Basic::U32), ready_lookup_image_fn_, args));
            module_.OpBranch(merge_label);
            AddLabel(merge_label);
            if (current_block_ < block_exit_labels_.size()) {
                block_exit_labels_[current_block_] = merge_label;
            }
            index = module_.OpLoad(T(Basic::U32), ready_picked_index_var_);
        }
    } else {
        // With the lazy declaration the pickers take no sharp parameters, so a non-uniform
        // sharp cannot ask them and the hash stays the only resolver.
        if (ready_->tsharp_index && !ReadyIndexPickLazy() && (!index_only || sharp_uniform)) {
            if (index_only) {
                index = ReadyIndexPick(slot, false, {});
            } else {
                fill_args();
                const std::vector<Sirit::Id> sharp{args[0], args[1], args[2], args[3],
                                                   args[4], args[5], args[6], args[7]};
                index = ReadyIndexPick(slot, false, sharp);
            }
        }
        if (index.value == 0) {
            if (ready_lookup_image_fn_.value == 0) {
                Fail("ready_dynamic", "missing Ready T# table");
                return {};
            }
            fill_args();
            index = module_.OpFunctionCall(T(Basic::U32), ready_lookup_image_fn_, args);
        }
    }
    const bool uniform_index = ready_->uniform_index && sharp_uniform;
    if (uniform_index) {
        index = ReadyIndexUniform(index);
    } else {
        module_.Decorate(index, spv::Decoration::NonUniform);
    }
    const auto kind = BindlessImageKindOf(resource, spec);
    const Sirit::Id array = BindlessImageArray(kind, image_type);
    const Sirit::Id element =
        module_.OpAccessChain(Ptr(spv::StorageClass::UniformConstant, image_type), array, index);
    if (!uniform_index) {
        module_.Decorate(element, spv::Decoration::NonUniform);
    }
    const Sirit::Id loaded = module_.OpLoad(image_type, element);
    if (!uniform_index) {
        module_.Decorate(loaded, spv::Decoration::NonUniform);
    }
    return loaded;
}

Sirit::Id Builder::ReadyLoadSampler(const Ir::Inst& inst, const Ir::MemInfo& mem, u32 slot) {
    if (ready_control_var_.value == 0 || slot >= plan_.resources.size()) {
        Fail("ready_dynamic", "missing Ready S# table");
        return {};
    }
    const auto inst_args = program_.Args(inst);
    if (mem.sampler_arg == Ir::NoArg || mem.sampler_arg + 4u > inst_args.size()) {
        Fail("ready_descriptor", "sampler op lacks 4-word S# operand");
        return {};
    }
    const Plan::Resource& resource = plan_.resources[slot];
    std::array<Sirit::Id, 5> args{};
    const auto sharp_arg = [&](u32 id) -> Sirit::Id {
        if (id < lazy_sharp_state_.size() && lazy_sharp_state_[id] == 3) {
            const auto value = EmitLazySharpDupValue(id);
            if (value.value != 0) {
                return AsU32(value);
            }
        }
        return AsU32(Value(id));
    };
    const auto fill_args = [&] {
        for (u32 i = 0; i < 4; ++i) {
            args[i] = sharp_arg(inst_args[mem.sampler_arg + i]);
        }
    };
    args[4] = ConstU32(
        ReadySamplerSpecKey(resource, SamplerSpec(resource.slot), SamplerAppliesSceneMipBias(slot)));
    const bool sharp_uniform = ReadySharpUniform(inst, mem, true);
    Sirit::Id index{};
    const bool lazy = ReadyIndexPickLazy() && sharp_uniform &&
                      ready_picked_index_var_.value != 0;
    const bool index_only = ready_->index_only && !ready_->verify;
    if (lazy) {
        index = ReadyIndexPick(slot, true, {});
    }
    if (lazy && index.value != 0) {
        if (!index_only) {
            const auto b1 = T(Basic::Bool);
            const auto then_label = module_.OpLabel();
            const auto else_label = module_.OpLabel();
            const auto merge_label = module_.OpLabel();
            const auto has_index = module_.OpINotEqual(
                b1, index, ConstU32(Shader::AbiV2::ReadyNoIndex));
            module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(has_index, then_label, else_label);
            module_.AddLabel(then_label);
            module_.OpStore(ready_picked_index_var_, index);
            module_.OpBranch(merge_label);
            module_.AddLabel(else_label);
            if (ready_lookup_sampler_fn_.value == 0) {
                Fail("ready_dynamic", "missing Ready S# table");
                return {};
            }
            fill_args();
            module_.OpStore(ready_picked_index_var_,
                            module_.OpFunctionCall(T(Basic::U32), ready_lookup_sampler_fn_, args));
            module_.OpBranch(merge_label);
            AddLabel(merge_label);
            if (current_block_ < block_exit_labels_.size()) {
                block_exit_labels_[current_block_] = merge_label;
            }
            index = module_.OpLoad(T(Basic::U32), ready_picked_index_var_);
        }
    } else {
        // Same as the image path: a non-uniform sharp under the lazy declaration goes to
        // the hash lookup, never to a picker that has no parameters.
        if (ready_->tsharp_index && !ReadyIndexPickLazy() && (!index_only || sharp_uniform)) {
            if (index_only) {
                index = ReadyIndexPick(slot, true, {});
            } else {
                fill_args();
                const std::vector<Sirit::Id> sharp{args[0], args[1], args[2], args[3]};
                index = ReadyIndexPick(slot, true, sharp);
            }
        }
        if (index.value == 0) {
            if (ready_lookup_sampler_fn_.value == 0) {
                Fail("ready_dynamic", "missing Ready S# table");
                return {};
            }
            fill_args();
            index = module_.OpFunctionCall(T(Basic::U32), ready_lookup_sampler_fn_, args);
        }
    }
    const bool uniform_index = ready_->uniform_index && sharp_uniform;
    if (uniform_index) {
        index = ReadyIndexUniform(index);
    } else {
        module_.Decorate(index, spv::Decoration::NonUniform);
    }
    const Sirit::Id sampler_type = module_.TypeSampler();
    const Sirit::Id array = BindlessSamplerArray(sampler_type);
    const Sirit::Id element = module_.OpAccessChain(
        Ptr(spv::StorageClass::UniformConstant, sampler_type), array, index);
    if (!uniform_index) {
        module_.Decorate(element, spv::Decoration::NonUniform);
    }
    const Sirit::Id loaded = module_.OpLoad(sampler_type, element);
    if (!uniform_index) {
        module_.Decorate(loaded, spv::Decoration::NonUniform);
    }
    return loaded;
}

} // namespace GcnV2::Spirv
