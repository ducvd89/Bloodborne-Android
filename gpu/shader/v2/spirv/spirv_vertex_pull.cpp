// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: BB_V2_READY_VERTEX_PULL. A Ready vertex module loads its fetch-shader
// attributes itself through the guest page table, as the fetch shader does on GCN: the V# from
// the user-data table, the element at base + inst_offset + index * stride, the data/number
// format and DST_SEL decoded at run time. The module then declares no vertex inputs and does not
// depend on any V# field, so the CPU binds no vertex buffers and a pipeline needs no vertex
// state (what a precompiled pipeline or a device-generated draw needs too).
//
// BB_V2_READY_TYPED_HW: the draw's flat row carries each pulled attribute's V# words and the
// resolved device address of its base prefix (ReadyFlatPullAttr). The draw-time caller reads that
// entry once per attribute and hands the words and the BDA to the fetch decoder, so the module
// neither walks the page table for the V# per vertex nor for an element inside the resolved
// prefix; an attribute the row could not resolve keeps the old reader.
//
// BB_V2_READY_TYPED_SPEC: a fetch shader's typed load carries dfmt/nfmt in its instruction (and
// VertexStageHash names them), so the module gets one pulled-vertex decoder per such format with
// the element's widths and conversion folded in. A BUFFER_LOAD_FORMAT_* load has no instruction
// format: with BB_V2_READY_TYPED_PULL the CPU puts the draw's V# format into the pulled stage
// state (and hash) before the module is selected, so that format is folded too (or, for a format
// the typed decoder refuses, the generic decoder is pinned to it and the module is still keyed by
// it); without the switch one shared module keeps the generic runtime decoder.
//
// The element decoder is the shared ready_typed_element (spirv_ready_typed.cpp), the same one a
// BB_V2_READY_TYPED buffer load calls: this file only forms the attribute's address and its GCN
// structured-buffer bound, and caches one call per pulled attribute.
#include "shader/abi_v2/ready.h"
#include "shader/abi_v2/ready_gpu_prep.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

void Builder::DeclareVertexPull() {
    EmitVertexPull(nullptr);
    if (ready_ == nullptr || !ready_->typed_spec || vertex_ == nullptr) {
        return;
    }
    std::vector<ReadyTypedFormat> formats;
    for (const auto& attr : vertex_->pulled) {
        ReadyTypedFormat format;
        if (!ReadyTypedPulledFormat(attr, format)) {
            continue;
        }
        bool seen = false;
        for (const auto& existing : formats) {
            seen = seen || existing.Key() == format.Key();
        }
        if (!seen) {
            formats.push_back(format);
        }
    }
    for (const auto& format : formats) {
        EmitVertexPull(&format);
    }
}

void Builder::EmitVertexPull(const ReadyTypedFormat* spec) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto uvec4 = Vec(u32_type, 4);
    const bool typed_hw = ready_ != nullptr && ready_->typed_hw && ready_->flat_roots &&
                          !ready_->multistage;

    // uvec4 vertex_pull(v0, v1, v2, v3, index, inst_offset, format_override[, bda_lo, bda_hi,
    //                    resolved_bytes])
    std::vector<Sirit::Id> param_types(7, u32_type);
    if (typed_hw) {
        // BB_V2_READY_TYPED_HW: the V#'s resolved device base and the span the draw's flat row
        // verified for it; zero leaves the element on the page-table reader.
        param_types.push_back(u32_type); // bda_lo
        param_types.push_back(u32_type); // bda_hi
        param_types.push_back(u32_type); // resolved bytes
    }
    const auto fn_type = module_.TypeFunction(uvec4, param_types);
    const auto function =
        module_.OpFunction(uvec4, spv::FunctionControlMask::MaskNone, fn_type);
    module_.Name(function, spec != nullptr ? "ready_vertex_pull_spec" : "ready_vertex_pull");
    if (spec == nullptr) {
        vertex_pull_fn_ = function;
    } else {
        vertex_pull_spec_fns_.emplace_back(spec->Key(), function);
    }
    std::array<Sirit::Id, 4> v{};
    for (auto& word : v) {
        word = module_.OpFunctionParameter(u32_type);
    }
    const auto index = module_.OpFunctionParameter(u32_type);
    const auto inst_offset = module_.OpFunctionParameter(u32_type);
    const auto override_fmt = module_.OpFunctionParameter(u32_type);
    Sirit::Id flat_base{};
    Sirit::Id flat_size{};
    Sirit::Id bda_lo{};
    Sirit::Id bda_hi{};
    if (typed_hw) {
        bda_lo = module_.OpFunctionParameter(u32_type);
        bda_hi = module_.OpFunctionParameter(u32_type);
        flat_size = module_.OpFunctionParameter(u32_type);
    }
    module_.AddLabel(module_.OpLabel());
    if (typed_hw) {
        flat_base = ReadyPointer(bda_lo, bda_hi);
    }

    const auto bits = [&](Sirit::Id value, u32 offset, u32 count) {
        return module_.OpBitFieldUExtract(u32_type, value, ConstU32(offset), ConstU32(count));
    };
    const auto eq = [&](Sirit::Id a, u32 c) { return module_.OpIEqual(b1, a, ConstU32(c)); };
    // The V# fields (Gcn::Buffer): a 40-bit base, STRIDE [29:16] of word 1, NUM_RECORDS.
    const auto stride = bits(v[1], 16, 14);
    const auto records = v[2];
    // The element's own size decides the stride-0 bound; the shared decoder owns the widths.
    Sirit::Id total{};
    Sirit::Id element_bytes{};
    if (spec != nullptr) {
        u32 sum = 0;
        for (u32 c = 0; c < 4; ++c) {
            sum += ReadyTypedWidth(spec->dfmt, c);
        }
        total = ConstU32(sum);
        element_bytes = ConstU32((sum + 7u) / 8u);
    } else {
        const auto widths = ReadyTypedLayoutCall(v[3], override_fmt);
        Sirit::Id sum = ConstU32(0);
        for (u32 c = 0; c < 4; ++c) {
            sum = module_.OpIAdd(u32_type, sum,
                                 module_.OpCompositeExtract(u32_type, widths, c));
        }
        total = sum;
        element_bytes = module_.OpShiftRightLogical(u32_type, total, ConstU32(3));
    }
    const auto dwords = module_.OpShiftRightLogical(
        u32_type, module_.OpIAdd(u32_type, total, ConstU32(31)), ConstU32(5));
    // GCN's structured-buffer range check: an index past NUM_RECORDS (or, with stride 0, an
    // element past NUM_RECORDS bytes) reads zero.
    const auto element_end =
        module_.OpIAdd(u32_type, inst_offset, element_bytes);
    const auto in_range = module_.OpSelect(b1, eq(stride, 0),
                                           module_.OpULessThanEqual(b1, element_end, records),
                                           module_.OpULessThan(b1, index, records));
    const auto readable =
        module_.OpLogicalAnd(b1, in_range, module_.OpINotEqual(b1, dwords, ConstU32(0)));
    const auto byte_offset = module_.OpIAdd(
        u64_type, module_.OpUConvert(u64_type, inst_offset),
        module_.OpIMul(u64_type, module_.OpUConvert(u64_type, index),
                       module_.OpUConvert(u64_type, stride)));
    // DST_SEL as VertexInputValue applies it (the V# word 3 select bits); a specialized decoder
    // folded the format's own selects in already, except a pulled attribute's (the V#'s select
    // is draw state, not part of the stage hash).
    const auto dst_sel = spec != nullptr && !spec->dynamic_dst_sel
                             ? ConstU32(spec->dst_sel)
                             : bits(v[3], 0, 12);
    const Sirit::Id element =
        ReadyTypedElement(v, byte_offset, readable, override_fmt, dst_sel, true, flat_base,
                          flat_size, spec);
    module_.OpReturnValue(element);
    module_.OpFunctionEnd();
}

Sirit::Id Builder::ReadyVertexPullFn(const ReadyTypedFormat* spec) const {
    if (spec != nullptr) {
        for (const auto& entry : vertex_pull_spec_fns_) {
            if (entry.first == spec->Key()) {
                return entry.second;
            }
        }
    }
    return vertex_pull_fn_;
}

Sirit::Id Builder::PulledVertexComponent(u32 attribute, u32 component) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto uvec4 = Vec(u32_type, 4);
    Sirit::Id& cached = pulled_values_[attribute];
    if (cached.value == 0) {
        const auto& a = vertex_->pulled[attribute];
        std::array<Sirit::Id, 4> words{};
        Sirit::Id bda_lo{};
        Sirit::Id bda_hi{};
        Sirit::Id resolved{};
        const bool typed_hw = ready_ != nullptr && ready_->typed_hw && ready_->flat_roots &&
                              !ready_->multistage &&
                              attribute < Shader::AbiV2::ReadyFlatPullAttrCount &&
                              ready_flat_buf_word_vars_[0].value != 0;
        if (typed_hw) {
            // BB_V2_READY_TYPED_HW: one ReadyFlatPullAttr from the draw's flat row: the V# words
            // the CPU/prep read once per draw, its resolved base and verified prefix. A zero row
            // or an unresolved entry (valid 0) falls back to the page-table reads below.
            const auto& vars = ready_flat_buf_word_vars_;
            const auto row = module_.OpLoad(u64_type, ready_flat_bda_var_);
            const auto zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
            const auto offset = ConstU64(Shader::AbiV2::ReadyFlatPullAttrRowOffsetSingle +
                                         u64(attribute) * sizeof(Shader::AbiV2::ReadyFlatPullAttr));
            const auto entry = module_.OpSelect(
                u64_type,
                module_.OpINotEqual(b1, row, ConstU64(0)),
                module_.OpIAdd(u64_type, row, offset), zero);
            const auto load_vec = [&](Sirit::Id address) {
                return ReadyBdaLoad(uvec4, address, 4u);
            };
            const auto low = load_vec(entry);
            const auto high = load_vec(module_.OpIAdd(u64_type, entry, ConstU64(16)));
            for (u32 i = 0; i < 4; ++i) {
                module_.OpStore(vars[i],
                                module_.OpCompositeExtract(u32_type, low, i));
                module_.OpStore(vars[4 + i],
                                module_.OpCompositeExtract(u32_type, high, i));
            }
            const auto valid =
                module_.OpINotEqual(b1, module_.OpLoad(u32_type, vars[7]), ConstU32(0));
            // The slow arm replaces the entry with the four V# dwords read through the page
            // table, exactly the old path.
            const auto table = module_.OpBitwiseAnd(
                u64_type,
                ReadyPointer(UserDataWord(a.sgpr_base), UserDataWord(a.sgpr_base + 1u)),
                ConstU64(0xFFFFFFFFFFFFull));
            const auto miss = module_.OpLabel();
            const auto merge = module_.OpLabel();
            module_.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(valid, merge, miss);
            AddLabel(miss);
            const auto fallback = ReadyReadSharpWords(table, a.dword_offset);
            for (u32 i = 0; i < 4; ++i) {
                module_.OpStore(vars[i], fallback[i]);
            }
            for (u32 i = 4; i < 8; ++i) {
                module_.OpStore(vars[i], ConstU32(0));
            }
            module_.OpBranch(merge);
            AddLabel(merge);
            if (current_block_ < block_exit_labels_.size()) {
                block_exit_labels_[current_block_] = merge;
            }
            for (u32 i = 0; i < 4; ++i) {
                words[i] = module_.OpLoad(u32_type, vars[i]);
            }
            bda_lo = module_.OpLoad(u32_type, vars[4]);
            bda_hi = module_.OpLoad(u32_type, vars[5]);
            resolved = module_.OpShiftLeftLogical(u32_type,
                                                  module_.OpLoad(u32_type, vars[6]),
                                                  ConstU32(2));
        } else {
            // The fetch shader's S_LOAD of the V#: a 48-bit table pointer in the user-data pair.
            const auto table = module_.OpBitwiseAnd(
                u64_type,
                ReadyPointer(UserDataWord(a.sgpr_base), UserDataWord(a.sgpr_base + 1u)),
                ConstU64(0xFFFFFFFFFFFFull));
            const auto vsharp = ReadyReadSharpWords(table, a.dword_offset);
            for (u32 i = 0; i < 4; ++i) {
                words[i] = vsharp[i];
            }
            bda_lo = ConstU32(0);
            bda_hi = ConstU32(0);
            resolved = ConstU32(0);
        }
        // The index the vertex input binding would use: gl_VertexIndex for per-vertex data;
        // per-instance data advances every `step rate` instances from the first instance
        // (VK_EXT_vertex_attribute_divisor, as the old pipeline's divisor state).
        Sirit::Id index{};
        const u32 divisor = a.instance_data == 1 ? vertex_->step_rate_0
                            : a.instance_data == 2 ? vertex_->step_rate_1 : 1u;
        if (a.instance_data == 0) {
            index = VertexBuiltin(spv::BuiltIn::VertexIndex);
        } else if (divisor == 1) {
            index = VertexBuiltin(spv::BuiltIn::InstanceIndex);
        } else {
            const auto first = VertexBuiltin(spv::BuiltIn::BaseInstance);
            const auto relative = module_.OpISub(u32_type,
                                                 VertexBuiltin(spv::BuiltIn::InstanceIndex), first);
            index = divisor == 0 ? first
                                 : module_.OpIAdd(u32_type, first,
                                                  module_.OpUDiv(u32_type, relative,
                                                                 ConstU32(divisor)));
        }
        const u32 override_fmt = a.data_format != 0 ? u32(a.data_format) | (u32(a.num_format) << 8)
                                                    : 0u;
        // BB_V2_READY_TYPED_SPEC: a typed attribute's format is in the fetch instruction, and an
        // untyped one's was copied from the V# into the pulled stage state (and its hash), so the
        // module's per-format pulled decoder applies; without that format the generic decoder
        // reads the V# at run time.
        ReadyTypedFormat spec;
        const bool spec_ok = ready_ != nullptr && ready_->typed_spec &&
                             ReadyTypedPulledFormat(a, spec);
        std::vector<Sirit::Id> args{words[0], words[1], words[2], words[3], index,
                                    ConstU32(a.inst_offset), ConstU32(override_fmt)};
        if (ready_ != nullptr && ready_->typed_hw && ready_->flat_roots &&
            !ready_->multistage) {
            args.push_back(bda_lo);
            args.push_back(bda_hi);
            args.push_back(resolved);
        }
        cached = module_.OpFunctionCall(Vec(u32_type, 4),
                                        ReadyVertexPullFn(spec_ok ? &spec : nullptr), args);
    }
    return NoteType(module_.OpCompositeExtract(u32_type, cached, component), u32_type);
}

} // namespace GcnV2::Spirv
