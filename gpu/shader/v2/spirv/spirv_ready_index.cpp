// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// BB_V2_READY_TSHARP_INDEX: the Ready ABI's T#/S# bindless indices computed on the CPU. The
// admission already resolves every descriptor of an admitted draw by value, and publication
// turns each (sharp, spec) into a bindless array index; the draw's push block carries those
// indices so the module reads one instead of hashing the sharp and walking the Set 2 table.
// A 0xFFFF entry (and any ordinal past the eight per stage) keeps the old hash lookup: the
// index block is an optimization, never the only way to resolve a descriptor.
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shader/v2/ir/uses.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {
namespace {

/// The dense ordinal of `slot` among the plan's resources of one kind. The CPU reproduces it by
/// counting the same kind over `pipeline.V2Descriptors(stage)` (plan order there too).
u32 OrdinalOf(const Plan::Plan& plan, u32 slot, Plan::ResourceKind kind) {
    u32 ordinal = 0;
    for (u32 i = 0; i < slot && i < plan.resources.size(); ++i) {
        if (plan.resources[i].kind == kind) {
            ++ordinal;
        }
    }
    return ordinal;
}

/// The image kinds whose T#/S# operands ReadyLoadImage/ReadyLoadSampler resolve. A store or an
/// atomic reads its descriptor the same way, but the Ready admission keeps those off this path,
/// so they never become a lazy target.
bool ReadyImageKind(Ir::MemKind kind) {
    return kind == Ir::MemKind::ImageSample || kind == Ir::MemKind::ImageGather ||
           kind == Ir::MemKind::ImageLoad || kind == Ir::MemKind::ImageQuery;
}

} // namespace

void Builder::DeclareReadyIndexScratch() {
    if (ready_ == nullptr) {
        return;
    }
    // BB_V2_READY_INDEX_PROLOGUE: the prologue is emitted only with flat roots (the same module
    // that reads the row), so the variable exists exactly when EmitReadyFlatPrologue stores it.
    if (ready_->tsharp_index && ready_->index_prologue && ready_->flat_roots) {
        const auto u32_type = T(Basic::U32);
        const auto u32_ptr = Ptr(spv::StorageClass::Function, u32_type);
        const auto b1_ptr = Ptr(spv::StorageClass::Function, T(Basic::Bool));
        const auto vec4_ptr = Ptr(spv::StorageClass::Function, Vec(u32_type, 4));
        ready_index_epoch_ok_var_ = module_.AddLocalVariable(b1_ptr, spv::StorageClass::Function);
        module_.Name(ready_index_epoch_ok_var_, "ready_index_epoch_ok");
        ready_index_image_vec_var_ =
            module_.AddLocalVariable(vec4_ptr, spv::StorageClass::Function);
        module_.Name(ready_index_image_vec_var_, "ready_index_image_vec");
        ready_index_sampler_vec_var_ =
            module_.AddLocalVariable(vec4_ptr, spv::StorageClass::Function);
        module_.Name(ready_index_sampler_vec_var_, "ready_index_sampler_vec");
    }
    if (!ready_->tsharp_index || !ready_->lazy_sharp || ready_->verify) {
        return;
    }
    const auto u32_ptr = Ptr(spv::StorageClass::Function, T(Basic::U32));
    ready_picked_index_var_ = module_.AddLocalVariable(u32_ptr, spv::StorageClass::Function);
    module_.Name(ready_picked_index_var_, "ready_picked_index");
}

void Builder::PrepareLazySharpLoads() {
    lazy_sharp_state_.assign(program_.values.size(), 0);
    lazy_sharp_dup_epoch_.assign(program_.values.size(), 0);
    lazy_sharp_loads_.clear();
    if (ready_ == nullptr || !ready_->lazy_sharp || !ready_->tsharp_index || ready_->verify ||
        !ready_->allow_images) {
        return;
    }
    // A descriptor S_LOAD may be moved into the image fallback branch only when every word it
    // produces is used by an image operation and only as its T#/S# operand. A multi-word image is
    // several IR nodes of one group that all carry the instruction's args, so the users are
    // compared by group rather than by instruction.
    //
    // A load whose words feed several image groups (the guest's S_LOAD_DWORDX16 loads two T# or
    // four S# at once) is still deferred: each image's fallback re-emits the scalar load in its
    // own arm (EmitLazySharpDupValue), so a current CPU index skips every word and a missing one
    // still sees exactly the guest words. A load read anywhere outside a T#/S# operand keeps its
    // guest position: duplicating it would duplicate a side-effect-free read, but an unrelated
    // consumer would have no arm to duplicate it into.
    const Ir::UseIndex uses = Ir::BuildUses(program_);
    for (const Ir::Block& block : program_.blocks) {
        for (u32 index = 0; index < block.insts.size(); ++index) {
            const Ir::Inst& inst = block.insts[index];
            if (!Ir::IsMemoryOp(inst.op) || inst.imm >= program_.mem.size()) {
                continue;
            }
            const Ir::MemInfo& mem = program_.mem[inst.imm];
            // Only the group leader emits; a word > 0 is a no-op in EmitMemory.
            if (mem.kind != Ir::MemKind::ScalarLoad || mem.word != 0 || mem.words == 0) {
                continue;
            }
            const std::vector<u32> results = MemResults(inst.imm);
            if (results.empty()) {
                continue;
            }
            u32 user_group = Ir::NoValue;
            bool multi_group = false;
            bool any = false;
            bool ok = true;
            for (const u32 id : results) {
                if (id == Ir::NoValue) {
                    continue;
                }
                if (!program_.Value(id).uniform) {
                    ok = false;
                    break;
                }
                for (const Ir::Use& use : uses.UsesOf(id)) {
                    if (use.kind != Ir::UseKind::Inst || use.block != block.order ||
                        use.block >= program_.blocks.size() ||
                        use.index >= program_.blocks[use.block].insts.size()) {
                        ok = false;
                        break;
                    }
                    const Ir::Inst& user = program_.blocks[use.block].insts[use.index];
                    if (!Ir::IsMemoryOp(user.op) || user.imm >= program_.mem.size()) {
                        ok = false;
                        break;
                    }
                    const Ir::MemInfo& image = program_.mem[user.imm];
                    if (!ReadyImageKind(image.kind)) {
                        ok = false;
                        break;
                    }
                    // A multi-word image is one group of IR nodes that all carry the same
                    // instruction args; the users must all be image operations.
                    if (user_group == Ir::NoValue) {
                        user_group = image.group;
                    } else if (image.group != user_group) {
                        multi_group = true;
                    }
                    const auto args = program_.Args(user);
                    const bool tsharp = image.resource_arg != Ir::NoArg &&
                                        use.arg >= image.resource_arg &&
                                        use.arg < image.resource_arg + 8u &&
                                        args.size() >= image.resource_arg + 8u;
                    const bool ssharp = image.sampler_arg != Ir::NoArg &&
                                        use.arg >= image.sampler_arg &&
                                        use.arg < image.sampler_arg + 4u &&
                                        args.size() >= image.sampler_arg + 4u;
                    if (!tsharp && !ssharp) {
                        ok = false;
                        break;
                    }
                    const u32 slot = user.imm < plan_.node_slots.size()
                                         ? plan_.node_slots[user.imm]
                                         : Plan::NoSlot;
                    if (slot == Plan::NoSlot || slot >= plan_.resources.size() ||
                        plan_.resources[slot].kind != Plan::ResourceKind::Image) {
                        ok = false;
                        break;
                    }
                    any = true;
                }
                if (!ok) {
                    break;
                }
            }
            if (!ok || !any) {
                continue;
            }
            for (const u32 id : results) {
                if (id == Ir::NoValue || id >= lazy_sharp_state_.size()) {
                    continue;
                }
                lazy_sharp_state_[id] = multi_group ? 3 : 1;
                lazy_sharp_loads_.emplace(id, std::pair<u32, u32>{block.order, index});
            }
        }
    }
}

void Builder::EmitLazySharpValue(u32 id) {
    if (id >= lazy_sharp_state_.size() || lazy_sharp_state_[id] != 1 ||
        value_ready_[id] != 0) {
        return;
    }
    const auto it = lazy_sharp_loads_.find(id);
    if (it == lazy_sharp_loads_.end()) {
        return;
    }
    const u32 block = it->second.first;
    const u32 index = it->second.second;
    if (block >= program_.blocks.size() || index >= program_.blocks[block].insts.size()) {
        return;
    }
    const Ir::Inst& inst = program_.blocks[block].insts[index];
    if (inst.imm >= program_.mem.size()) {
        return;
    }
    const Ir::MemInfo& mem = program_.mem[inst.imm];
    const std::vector<u32> results = MemResults(inst.imm);
    // Mark the whole group in progress first: translating the load reads its address operands,
    // which may themselves be lazy loads (a nested SRT root), and must not re-enter this one.
    for (const u32 word : results) {
        if (word != Ir::NoValue && word < lazy_sharp_state_.size()) {
            lazy_sharp_state_[word] = 2;
        }
    }
    if (!EmitScalarLoad(inst, mem)) {
        // Keep the words "in progress" (2) so the failed load is not retried: Value() then
        // reports the missing definition and Generate fails with its reason, not stale output.
        return;
    }
    for (const u32 word : results) {
        if (word == Ir::NoValue || word >= lazy_sharp_state_.size()) {
            continue;
        }
        lazy_sharp_state_[word] = value_ready_[word] != 0 ? 0 : 1;
    }
}

Sirit::Id Builder::EmitLazySharpDupValue(u32 id) {
    // BB_V2_READY_LAZY_SHARP, multi-image form: this descriptor word is used only as an image's
    // T#/S# operand, and several images share the S_LOAD that produced it. Each image's fallback
    // arm emits its own copy here, so no value crosses a branch and a draw with a CPU index
    // never runs the load. Unlike the single-user form the copy is always fresh: a value already
    // emitted for another branch is not dominated here.
    if (id >= lazy_sharp_state_.size() || lazy_sharp_state_[id] != 3) {
        return {};
    }
    if (value_ready_[id] != 0 && id < lazy_sharp_dup_epoch_.size() &&
        lazy_sharp_dup_epoch_[id] == label_epoch_) {
        // A copy already emitted in this straight-line block (the other descriptor words of the
        // same S_LOAD read by one fill_args) dominates this use; a copy from a sibling branch
        // carries an older epoch and is emitted again.
        return values_[id];
    }
    const auto it = lazy_sharp_loads_.find(id);
    if (it == lazy_sharp_loads_.end()) {
        return {};
    }
    const u32 block = it->second.first;
    const u32 index = it->second.second;
    if (block >= program_.blocks.size() || index >= program_.blocks[block].insts.size()) {
        return {};
    }
    const Ir::Inst& inst = program_.blocks[block].insts[index];
    if (inst.imm >= program_.mem.size()) {
        return {};
    }
    const Ir::MemInfo& mem = program_.mem[inst.imm];
    const std::vector<u32> results = MemResults(inst.imm);
    for (const u32 word : results) {
        if (word != Ir::NoValue && word < lazy_sharp_state_.size()) {
            lazy_sharp_state_[word] = 2;
        }
    }
    if (!EmitScalarLoad(inst, mem)) {
        // Keep the words "in progress" (2), like the single-user form: the load's own failure is
        // already recorded, and a retry from a sibling use cannot succeed.
        return {};
    }
    for (const u32 word : results) {
        if (word != Ir::NoValue && word < lazy_sharp_state_.size()) {
            lazy_sharp_state_[word] = 3;
            if (word < lazy_sharp_dup_epoch_.size()) {
                lazy_sharp_dup_epoch_[word] = label_epoch_;
            }
        }
    }
    if (id >= value_ready_.size() || value_ready_[id] == 0) {
        return {};
    }
    return values_[id];
}

void Builder::DeclareReadyIndexPick() {
    if (ready_ == nullptr || !ready_->tsharp_index) {
        return;
    }
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto storage = spv::StorageClass::StorageBuffer;
    const auto fn_u32_ptr = Ptr(spv::StorageClass::Function, u32_type);
    const int aux_slot = ReadyAuxSlot();
    // BB_V2_READY_INDEX_PROLOGUE: one row address and one control-epoch load for the whole
    // shader. The picker functions cannot see the main function's locals, so both travel as
    // parameters. The row parameter exists only when the row itself is device-resolved
    // (gpu_flat_prep); the push-constant row is cheaper to recompute than to pass.
    const bool prologue = ready_->index_prologue && ready_->flat_roots;
    const bool batch_prologue = prologue && (aux_slot >= 0 || ready_->gpu_flat_prep);
    const bool index_only = ready_->index_only && !ready_->verify;
    if (ready_->slim_6mrt && index_only && batch_prologue) {
        // BB_V2_READY_SLIM_6MRT: ReadyIndexPick inlines the branchless uvec4 extract + OpSelect
        // directly at each image/sampler use, so no per-slot helper functions are needed.
        return;
    }
    // A stage's entries: fragment 0..7, vertex/local/export 8..15; HS/DS/GS read 0..7 from their
    // aux block in ReadyMultiStageFlatArgs (flat_bda + 512 + aux_slot * 384).
    const u32 base = IsVertexClass(stage_) ? Shader::AbiV2::ReadyIndexPerStage : 0;
    for (u32 slot = 0; slot < plan_.resources.size(); ++slot) {
        const auto& resource = plan_.resources[slot];
        const bool sampler = resource.kind == Plan::ResourceKind::Sampler;
        if (!sampler && resource.kind != Plan::ResourceKind::Image) {
            continue;
        }
        if (!ready_->allow_images) {
            continue;
        }
        const u32 ordinal =
            OrdinalOf(plan_, slot, sampler ? Plan::ResourceKind::Sampler : Plan::ResourceKind::Image);
        if (ordinal >= Shader::AbiV2::ReadyIndexPerStage) {
            continue; // beyond the block: the slot keeps the hash lookup
        }
        const u32 entry = base + ordinal;
        const u32 member = (sampler ? Shader::AbiV2::ReadyFirstSamplerIndexMember
                                    : Shader::AbiV2::ReadyFirstImageIndexMember) +
                           entry / 2u;
        const u32 shift = ((aux_slot >= 0 ? ordinal : entry) % 2u) * 16u;
        const u32 aux_byte_offset =
            aux_slot >= 0
                ? (sampler ? Shader::AbiV2::ReadyAuxSamplerIndexOffset(u32(aux_slot), ordinal / 2u)
                           : Shader::AbiV2::ReadyAuxImageIndexOffset(u32(aux_slot), ordinal / 2u))
                : 0u;
        const u32 spec_key =
            sampler ? ReadySamplerSpecKey(resource, SamplerSpec(resource.slot),
                                          SamplerAppliesSceneMipBias(slot))
                    : ReadyImageSpecKey(resource, ImageSpec(resource.slot));
        const Sirit::Id lookup =
            sampler ? ready_lookup_sampler_fn_ : ready_lookup_image_fn_;
        if (!index_only && lookup.value == 0) {
            return; // the control/lookup block was not declared: not a Ready image module
        }
        const bool lazy = ReadyIndexPickLazy();
        const u32 sharp_words = (lazy || index_only) ? 0u : (sampler ? 4u : 8u);
        std::vector<Sirit::Id> param_types(sharp_words, u32_type);
        if (batch_prologue) {
            param_types.push_back(u32_type);
        }
        if (prologue) {
            param_types.push_back(b1);
        }
        const auto fn_type = module_.TypeFunction(u32_type, param_types);
        const auto fn = module_.OpFunction(u32_type, spv::FunctionControlMask::MaskNone, fn_type);
        module_.Name(fn, sampler ? "ready_index_sampler_" + std::to_string(slot)
                                 : "ready_index_image_" + std::to_string(slot));
        std::vector<Sirit::Id> params(sharp_words);
        for (u32 i = 0; i < sharp_words; ++i) {
            params[i] = module_.OpFunctionParameter(u32_type);
        }
        Sirit::Id packed_arg{};
        Sirit::Id epoch_ok_arg{};
        if (batch_prologue) {
            packed_arg = module_.OpFunctionParameter(u32_type);
        }
        if (prologue) {
            epoch_ok_arg = module_.OpFunctionParameter(b1);
        }
        module_.AddLabel(module_.OpLabel());
        // A function's OpVariable instructions must be the first ones in its first block.
        Sirit::Id result_var{};
        if (!ready_->verify && !lazy && !index_only) {
            result_var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
        }
        Sirit::Id packed{};
        if (batch_prologue) {
            packed = packed_arg;
        } else if (aux_slot >= 0) {
            const Sirit::Id packed_var =
                module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
            module_.OpStore(packed_var, ConstU32(0xFFFFFFFFu));
            // BB_V2_GPU_FLAT_PREP: the aux block follows the row (base + draw id * stride); the
            // old compact push has no flat BDA member, so the row is recomputed here.
            const auto row = ready_->gpu_flat_prep
                                 ? ReadyRowBdaInline()
                                 : ReadyPointer(ReadyPushWord(Shader::AbiV2::ReadyFirstFlatMember),
                                                ReadyPushWord(Shader::AbiV2::ReadyFirstFlatMember +
                                                              1u));
            const auto row_ok = module_.OpINotEqual(b1, row, ConstU64(0));
            const auto row_load = module_.OpLabel();
            const auto row_merge = module_.OpLabel();
            module_.OpSelectionMerge(row_merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(row_ok, row_load, row_merge);
            module_.AddLabel(row_load);
            module_.OpStore(
                packed_var,
                ReadyBdaLoad(u32_type, module_.OpIAdd(u64_type, row, ConstU64(aux_byte_offset)),
                             4u));
            module_.OpBranch(row_merge);
            module_.AddLabel(row_merge);
            packed = NoteType(module_.OpLoad(u32_type, packed_var), u32_type);
        } else if (ready_->gpu_flat_prep) {
            // BB_V2_GPU_FLAT_PREP: the packed half lives in the compute-prepared row. A draw
            // without a row (the fallback) reads the zero page and keeps ReadyNoIndex, the same
            // value a host row the CPU could not fill would carry.
            const u32 base = sampler
                                 ? Shader::AbiV2::ReadyGpuRowSamplerIndexOffset(ready_->multistage)
                                 : Shader::AbiV2::ReadyGpuRowImageIndexOffset(ready_->multistage);
            const u32 word = member - (sampler ? Shader::AbiV2::ReadyFirstSamplerIndexMember
                                               : Shader::AbiV2::ReadyFirstImageIndexMember);
            const auto row = ReadyRowBdaInline();
            const auto row_ok = module_.OpINotEqual(b1, row, ConstU64(0));
            const auto zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
            const auto address = module_.OpSelect(
                u64_type, row_ok,
                module_.OpIAdd(u64_type, row, ConstU64(base + word * 4u)), zero);
            const auto loaded = ReadyBdaLoad(u32_type, address, 4u);
            packed = NoteType(module_.OpSelect(u32_type, row_ok, loaded, ConstU32(0xFFFFFFFFu)),
                              u32_type);
        } else {
            packed = ReadyPushWord(member);
        }
        if (ready_->uniform_flat && !batch_prologue) {
            // BB_V2_READY_UNIFORM_FLAT: every form above is a per-draw constant (the row or the
            // push block), so the has_index branch below can stay wave uniform.
            packed = ReadyBroadcast(packed);
        }
        const auto index = module_.OpBitFieldUExtract(u32_type, packed, ConstU32(shift),
                                                      ConstU32(16));
        // The hash lookup fails safe on an epoch bump (its entry epoch will not match), while a
        // pushed index resolved before the bump could name a bindless slot the new epoch freed:
        // only an index published under the table epoch the GPU holds now is used.
        Sirit::Id epoch_ok{};
        if (prologue) {
            epoch_ok = epoch_ok_arg;
        } else {
            Sirit::Id ctrl_epoch = module_.OpLoad(
                u32_type, module_.OpAccessChain(Ptr(storage, u32_type), ready_control_var_,
                                                ConstU32(0), ConstU32(5)));
            ctrl_epoch = NoteType(ctrl_epoch, u32_type);
            if (ready_->uniform_flat) {
                ctrl_epoch = ReadyBroadcast(ctrl_epoch);
            }
            epoch_ok = module_.OpIEqual(b1, ctrl_epoch, ReadyPushWord(10));
        }
        const auto has_value =
            module_.OpINotEqual(b1, index, ConstU32(Shader::AbiV2::ReadyNoIndex));
        const auto has_index = module_.OpLogicalAnd(b1, epoch_ok, has_value);
        if (index_only) {
            module_.OpReturnValue(module_.OpSelect(u32_type, has_index, index, ConstU32(0)));
            module_.OpFunctionEnd();
            (sampler ? ready_pick_sampler_fn_ : ready_pick_image_fn_).emplace(slot, fn);
            continue;
        }
        if (lazy) {
            // BB_V2_READY_LAZY_SHARP: the picker only answers "is a current CPU index here".
            // Its caller branches and runs the hash lookup (with the descriptor words) in the
            // fallback arm, so a draw with an index never loads T#/S# at all.
            module_.OpReturnValue(
                module_.OpSelect(u32_type, has_index, index,
                                 ConstU32(Shader::AbiV2::ReadyNoIndex)));
            module_.OpFunctionEnd();
            (sampler ? ready_pick_sampler_fn_ : ready_pick_image_fn_).emplace(slot, fn);
            continue;
        }
        std::vector<Sirit::Id> call_args = params;
        call_args.push_back(ConstU32(spec_key));
        if (ready_->verify) {
            // Verify mode is the oracle for the CPU index: the hash lookup still runs, a
            // disagreement lands in ReadyControlBuffer::index_mismatch (word 9), and the frame
            // follows the CPU index whenever its epoch is current (so it compares against C0).
            const auto hashed = module_.OpFunctionCall(u32_type, lookup, call_args);
            const auto differs = module_.OpINotEqual(b1, hashed, index);
            // Compare every pushed value, even one whose epoch already moved: that is exactly the
            // stale-index draw this walk-up flag must expose. The image still follows has_index.
            const auto mismatch = module_.OpLogicalAnd(b1, has_value, differs);
            const auto then_label = module_.OpLabel();
            const auto merge_label = module_.OpLabel();
            module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(mismatch, then_label, merge_label);
            module_.AddLabel(then_label);
            const auto mismatch_ptr = module_.OpAccessChain(
                Ptr(storage, u32_type), ready_control_var_, ConstU32(0), ConstU32(9));
            module_.OpAtomicIAdd(u32_type, mismatch_ptr, ConstU32(u32(spv::Scope::Device)),
                                 ConstU32(u32(spv::MemorySemanticsMask::MaskNone)), ConstU32(1));
            module_.OpBranch(merge_label);
            module_.AddLabel(merge_label);
            module_.OpReturnValue(module_.OpSelect(u32_type, has_index, index, hashed));
        } else {
            // One uniform branch on the pushed word: the hash lookup (and its loop) is not
            // executed for a draw whose CPU index is present.
            const auto then_label = module_.OpLabel();
            const auto else_label = module_.OpLabel();
            const auto merge_label = module_.OpLabel();
            module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(has_index, then_label, else_label);
            module_.AddLabel(then_label);
            module_.OpStore(result_var, index);
            module_.OpBranch(merge_label);
            module_.AddLabel(else_label);
            module_.OpStore(result_var, module_.OpFunctionCall(u32_type, lookup, call_args));
            module_.OpBranch(merge_label);
            module_.AddLabel(merge_label);
            module_.OpReturnValue(module_.OpLoad(u32_type, result_var));
        }
        module_.OpFunctionEnd();
        (sampler ? ready_pick_sampler_fn_ : ready_pick_image_fn_).emplace(slot, fn);
    }
}

Sirit::Id Builder::ReadyIndexPick(u32 slot, bool sampler,
                                  const std::vector<Sirit::Id>& sharp) {
    const int aux_slot = ReadyAuxSlot();
    if (ready_ != nullptr && ready_->slim_6mrt && ready_->index_only && !ready_->verify &&
        ready_->index_prologue && ready_->flat_roots && (aux_slot >= 0 || ready_->gpu_flat_prep) &&
        ready_->allow_images && slot < plan_.resources.size() &&
        ready_index_epoch_ok_var_.value != 0) {
        const auto kind = sampler ? Plan::ResourceKind::Sampler : Plan::ResourceKind::Image;
        const u32 ordinal = OrdinalOf(plan_, slot, kind);
        if (ordinal < Shader::AbiV2::ReadyIndexPerStage) {
            const u32 base = IsVertexClass(stage_) ? Shader::AbiV2::ReadyIndexPerStage : 0;
            const u32 entry = base + ordinal;
            const u32 shift = ((aux_slot >= 0 ? ordinal : entry) % 2u) * 16u;
            const auto u32_type = T(Basic::U32);
            const auto b1 = T(Basic::Bool);
            const auto vec = module_.OpLoad(
                Vec(u32_type, 4),
                sampler ? ready_index_sampler_vec_var_ : ready_index_image_vec_var_);
            const auto packed = module_.OpCompositeExtract(u32_type, vec, ordinal / 2u);
            const auto index = module_.OpBitFieldUExtract(u32_type, packed, ConstU32(shift),
                                                          ConstU32(16));
            const auto epoch_ok = module_.OpLoad(b1, ready_index_epoch_ok_var_);
            const auto has_value =
                module_.OpINotEqual(b1, index, ConstU32(Shader::AbiV2::ReadyNoIndex));
            const auto has_index = module_.OpLogicalAnd(b1, epoch_ok, has_value);
            return module_.OpSelect(u32_type, has_index, index, ConstU32(0));
        }
    }
    const auto& functions = sampler ? ready_pick_sampler_fn_ : ready_pick_image_fn_;
    const auto it = functions.find(slot);
    if (it == functions.end()) {
        return {};
    }
    std::vector<Sirit::Id> args = sharp;
    if (ready_ != nullptr && ready_->index_prologue && ready_->flat_roots) {
        // BB_V2_READY_INDEX_PROLOGUE: the picker's batched packed word and epoch_ok, loaded from
        // the entry block's locals (one uvec4 BDA load per stage and one SSBO read per shader).
        if (ReadyAuxSlot() >= 0 || ready_->gpu_flat_prep) {
            const u32 ordinal = OrdinalOf(
                plan_, slot, sampler ? Plan::ResourceKind::Sampler : Plan::ResourceKind::Image);
            const auto u32_type = T(Basic::U32);
            const auto vec = module_.OpLoad(
                Vec(u32_type, 4),
                sampler ? ready_index_sampler_vec_var_ : ready_index_image_vec_var_);
            args.push_back(module_.OpCompositeExtract(u32_type, vec, ordinal / 2u));
        }
        args.push_back(module_.OpLoad(T(Basic::Bool), ready_index_epoch_ok_var_));
    }
    return module_.OpFunctionCall(T(Basic::U32), it->second, args);
}

} // namespace GcnV2::Spirv
