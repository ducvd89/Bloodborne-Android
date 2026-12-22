// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the runtime typed-buffer decoder of the Ready modules. A Ready module
// binds no V# descriptors, so the element's data/number format and destination select must be
// decoded from the raw descriptor the shader carries (or from the instruction's own format, as
// TBUFFER_LOAD_FORMAT_* carries it). The same emitted decoder serves BB_V2_READY_TYPED buffer
// loads (spirv_buffer_format.cpp) and BB_V2_READY_VERTEX_PULL (spirv_vertex_pull.cpp): the two
// paths differ only in how they bound the element and form its address, never in what a format
// means. Formats outside PackedWidths read as zero (the callers refuse them at admission).
//
// BB_V2_READY_TYPED_SPEC: the format is translation-time state for a typed MTBUF load (the
// instruction carries it), a formatted V# (ModuleStageState hashes BufferFormatsState/
// TableFormatsState) and a typed pulled attribute (VertexStageHash carries data_format/nfmt).
// A module may then carry one ready_typed_element per such format with the widths, number
// conversion and DST_SEL folded in, instead of the generic runtime decoder: the format selects
// vanish, the element's dword count is a constant and only the conversion the format names is
// emitted. The generic decoder stays for a V# or pulled attribute whose format is only known at
// draw time.
//
// The formats are the ones the v2 formatted-load path lowers: 8, 16, 8_8, 32, 16_16, 10_11_11,
// 11_11_10, 10_10_10_2, 2_10_10_10, 8_8_8_8, 32_32, 16_16_16_16, 32_32_32, 32_32_32_32, with
// the number formats unorm, snorm, uscaled, sscaled, uint, sint, SnormNz for the 8- and 16-bit
// component widths GCN defines it for (gcn/formats.h MapNumberConversion; a wider descriptor
// reads as sint, which is what the old path's remap did) and, where the data format has one,
// float. The component values are the packed bits a GCN typed read writes to its VGPRs.
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

namespace {
/// The raw descriptor's DST_SEL bits as the decoder reads them (3 bits per component).
constexpr u32 PackSwizzle(const Gcn::CompMapping& mapping) {
    return u32(mapping.array[0]) | (u32(mapping.array[1]) << 3) |
           (u32(mapping.array[2]) << 6) | (u32(mapping.array[3]) << 9);
}
} // namespace

bool Builder::NeedsReadyTyped() const {
    if (stage_ == Stage::Vertex && vertex_ != nullptr && !vertex_->pulled.empty()) {
        return true;
    }
    for (const auto& mem : program_.mem) {
        if (mem.kind != Ir::MemKind::BufferLoad) {
            continue;
        }
        if ((mem.flags & Ir::MemTyped) != 0) {
            return true;
        }
        // BB_V2_READY_FORMATTED: a BUFFER_LOAD_FORMAT_* read has no instruction format, so the
        // decoder is emitted only when the flag lets the module take that read at all.
        if ((mem.flags & Ir::MemFormatted) != 0 && ready_ != nullptr &&
            ready_->allow_formatted) {
            return true;
        }
    }
    return false;
}

bool Builder::ReadyTypedFormatForMem(u32 mem_index, ReadyTypedFormat& out) const {
    if (mem_index >= program_.mem.size()) {
        return false;
    }
    const Ir::MemInfo& mem = program_.mem[mem_index];
    if (mem.kind != Ir::MemKind::BufferLoad || (mem.flags & Ir::MemTfe) != 0) {
        return false;
    }
    Plan::BufferFormat format;
    if ((mem.flags & Ir::MemTyped) != 0) {
        format = Plan::FormatOfInstruction(mem.dfmt, mem.nfmt);
        if (!format.valid || !ReadyTypedFormatDecodable(format)) {
            return false;
        }
    } else if ((mem.flags & Ir::MemFormatted) != 0 && ready_ != nullptr &&
               ready_->allow_formatted) {
        // The V#'s format reached the plan through ResolveBufferFormats and the stage key
        // (BufferFormatsState/TableFormatsState), so this module is selected only while the
        // draw's descriptor carries the same format.
        if (mem_index >= plan_.node_slots.size()) {
            return false;
        }
        const u32 slot = plan_.node_slots[mem_index];
        if (slot == Plan::NoSlot || slot >= plan_.resources.size()) {
            return false;
        }
        format = plan_.resources[slot].format;
        if (!format.valid || !Plan::FormatSupported(format)) {
            return false;
        }
    } else {
        return false;
    }
    out.dfmt = format.raw_dfmt;
    out.nfmt = format.raw_nfmt;
    out.dst_sel = PackSwizzle(format.swizzle);
    out.vertex_defaults = false;
    return true;
}

bool Builder::ReadyTypedPulledFormat(const PulledVertexAttribute& attr,
                                     ReadyTypedFormat& out) const {
    if (attr.data_format == 0) {
        // Off, the pull path shares one module across vertex formats and reads the format from
        // the V# at draw time; only the generic decoder can read that. On, the CPU copies the
        // V#'s format into the pulled stage state and hash even for a format the typed decoder
        // then refuses, so the generic decoder gets that keyed format and the module is no
        // longer shared across formats.
        return false;
    }
    const Plan::BufferFormat format =
        Plan::FormatOfInstruction(attr.data_format, attr.num_format);
    if (!format.valid || !ReadyTypedFormatDecodable(format)) {
        return false;
    }
    out.dfmt = format.raw_dfmt;
    out.nfmt = format.raw_nfmt;
    out.vertex_defaults = true;
    if (attr.static_dst_sel) {
        // BB_V2_READY_PULL_DST_SEL: the V#'s select is in the pulled stage state and its hash,
        // so the decoder emits it as constants.
        out.dst_sel = attr.dst_sel;
        out.dynamic_dst_sel = false;
    } else {
        out.dst_sel = PackSwizzle(format.swizzle);
        // The fetch shader applies the V#'s DST_SEL even to a typed load, and the V# is draw
        // state the stage hash does not carry: keep those selects on the runtime argument.
        out.dynamic_dst_sel = true;
    }
    return true;
}

void Builder::DeclareReadyTyped() {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const auto uvec4 = Vec(u32_type, 4);
    const auto bits = [&](Sirit::Id value, u32 offset, u32 count) {
        return module_.OpBitFieldUExtract(u32_type, value, ConstU32(offset), ConstU32(count));
    };
    const auto select_u32 = [&](Sirit::Id cond, Sirit::Id a, Sirit::Id b) {
        return module_.OpSelect(u32_type, cond, a, b);
    };
    const auto eq = [&](Sirit::Id a, u32 c) { return module_.OpIEqual(b1, a, ConstU32(c)); };

    // uvec4 ready_typed_layout(v3, override_fmt): the component bit widths of the effective
    // format. `override_fmt` is a typed instruction's dfmt/nfmt (low/high byte); zero means the
    // format is the V#'s own word 3. BB_V2_READY_TYPED_SPEC keeps it for the generic element.
    {
        const auto fn_type = module_.TypeFunction(uvec4, u32_type, u32_type);
        ready_typed_layout_fn_ =
            module_.OpFunction(uvec4, spv::FunctionControlMask::MaskNone, fn_type);
        module_.Name(ready_typed_layout_fn_, "ready_typed_layout");
        const auto v3 = module_.OpFunctionParameter(u32_type);
        const auto override_fmt = module_.OpFunctionParameter(u32_type);
        module_.AddLabel(module_.OpLabel());
        const auto has_override = module_.OpINotEqual(b1, override_fmt, ConstU32(0));
        const auto dfmt =
            select_u32(has_override, bits(override_fmt, 0, 8), bits(v3, 15, 4));
        Sirit::Id widths = ConstU32(0);
        for (u32 format = 1; format < 16; ++format) {
            if (const u32 packed = ReadyTypedPackedWidths(format); packed != 0) {
                widths = select_u32(eq(dfmt, format), ConstU32(packed), widths);
            }
        }
        std::array<Sirit::Id, 4> width{};
        for (u32 c = 0; c < 4; ++c) {
            width[c] = bits(widths, c * 8, 8);
        }
        module_.OpReturnValue(module_.OpCompositeConstruct(uvec4, width[0], width[1], width[2],
                                                           width[3]));
        module_.OpFunctionEnd();
    }

    // The generic element decoder: the format (dfmt/nfmt/DST_SEL) arrives from the call site's
    // descriptor word, so one function serves every draw a module may see.
    EmitReadyTypedElement(nullptr);
    if (!ready_->typed_spec) {
        return;
    }
    // BB_V2_READY_TYPED_SPEC: one decoder per format the module can name at translation time.
    std::vector<ReadyTypedFormat> formats;
    const auto add = [&](const ReadyTypedFormat& format) {
        for (const auto& existing : formats) {
            if (existing.Key() == format.Key()) {
                return;
            }
        }
        formats.push_back(format);
    };
    for (u32 i = 0; i < program_.mem.size(); ++i) {
        ReadyTypedFormat format;
        if (ReadyTypedFormatForMem(i, format)) {
            add(format);
        }
    }
    if (IsVertexClass(stage_) && vertex_ != nullptr) {
        for (const auto& attr : vertex_->pulled) {
            ReadyTypedFormat format;
            if (ReadyTypedPulledFormat(attr, format)) {
                add(format);
            }
        }
    }
    for (const auto& format : formats) {
        EmitReadyTypedElement(&format);
    }
}

void Builder::EmitReadyTypedElement(const ReadyTypedFormat* spec) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto i32_type = T(Basic::I32);
    const auto f32_type = T(Basic::F32);
    const auto b1 = T(Basic::Bool);
    const auto uvec4 = Vec(u32_type, 4);
    const auto bits = [&](Sirit::Id value, u32 offset, u32 count) {
        return module_.OpBitFieldUExtract(u32_type, value, ConstU32(offset), ConstU32(count));
    };
    const auto select_u32 = [&](Sirit::Id cond, Sirit::Id a, Sirit::Id b) {
        return module_.OpSelect(u32_type, cond, a, b);
    };
    const auto eq = [&](Sirit::Id a, u32 c) { return module_.OpIEqual(b1, a, ConstU32(c)); };

    // uvec4 ready_typed_element(v0, v1, v2, v3, byte_offset, readable, override_fmt, dst_sel,
    //                           vertex_defaults)
    // Reads the format's element at the V# base + byte_offset through the page table and decodes
    // it: the number format per component, then DST_SEL. `readable` (the caller's GCN bounds
    // check) gates every read, so an out-of-range element is all zero. `vertex_defaults` selects
    // the missing-W value: the vertex input's (0, 0, 0, 1) versus a typed read's zero.
    // A specialized body ignores the override_fmt and dst_sel arguments: the format is folded in.
    {
        std::vector<Sirit::Id> param_types{u32_type, u32_type, u32_type, u32_type, u64_type,
                                           b1,       u32_type, u32_type, b1};
        if (ready_->flat_roots) {
            // BB_V2_READY_FLAT_ROOTS: the V#'s resolved device address and its GCN byte size.
            param_types.push_back(u64_type);
            param_types.push_back(u32_type);
        }
        const auto fn_type = module_.TypeFunction(uvec4, param_types);
        const auto function =
            module_.OpFunction(uvec4, spv::FunctionControlMask::MaskNone, fn_type);
        module_.Name(function, spec != nullptr ? "ready_typed_element_spec"
                                               : "ready_typed_element");
        if (spec == nullptr) {
            ready_typed_element_fn_ = function;
        } else {
            ready_typed_spec_fns_.emplace_back(spec->Key(), function);
        }
        std::array<Sirit::Id, 4> v{};
        for (auto& word : v) {
            word = module_.OpFunctionParameter(u32_type);
        }
        const auto offset = module_.OpFunctionParameter(u64_type);
        const auto readable = module_.OpFunctionParameter(b1);
        const auto override_fmt = module_.OpFunctionParameter(u32_type);
        const auto dst_sel_arg = module_.OpFunctionParameter(u32_type);
        const auto vertex_defaults_arg = module_.OpFunctionParameter(b1);
        (void)vertex_defaults_arg;
        Sirit::Id flat_base{};
        Sirit::Id buffer_size{};
        if (ready_->flat_roots) {
            flat_base = module_.OpFunctionParameter(u64_type);
            buffer_size = module_.OpFunctionParameter(u32_type);
        }
        module_.AddLabel(module_.OpLabel());

        const auto fn_u32_ptr = Ptr(spv::StorageClass::Function, u32_type);
        const auto vec4_type = Vec(u32_type, 4);
        const std::vector<Sirit::Id> zero_words(4, ConstU32(0));
        const auto zero_vec = module_.ConstantComposite(vec4_type, zero_words);
        // BB_V2_READY_FLAT_ROOTS: the flat arm's window and whether it produced one. Every
        // Function OpVariable is declared here, before the block's first store.
        const bool slim_flat_only =
            ready_->slim_6mrt && ready_->flat_roots && ready_->flat_only && !ready_->verify;
        Sirit::Id flat_vec_var{};
        Sirit::Id flat_hit_var{};
        if (ready_->flat_roots && !slim_flat_only) {
            flat_vec_var = module_.AddLocalVariable(Ptr(spv::StorageClass::Function, vec4_type),
                                                    spv::StorageClass::Function);
            flat_hit_var = module_.AddLocalVariable(Ptr(spv::StorageClass::Function, b1),
                                                    spv::StorageClass::Function);
        }
        // BB_V2_READY_TYPED_FAST: the element is at most 16 bytes, so one 16-byte-aligned chunk
        // holds it unless it starts late in a chunk. Read the chunk(s) once behind the caller's
        // range check and take the element's dwords from that window; the per-dword reader was
        // up to eight dependent reads, each with its own selection. BB_V2_READY_FLAT_ROOTS uses
        // the same window (its flat arm needs the chunk read in verify to compare against).
        const bool fast = (ready_->typed_fast || ready_->flat_roots) && ready_->ReadsRealData() &&
                          (ready_read_vec_fn_.value != 0 || slim_flat_only);
        // BB_V2_READY_TYPED_LAZY_WINDOW: a flat hit never reads the page-table window, so the
        // window's ~70 VALU may move into the window arm. Verify keeps the eager form: its
        // comparison needs the window on the flat arm too.
        const bool lazy_window = fast && ready_->flat_roots && ready_->typed_lazy_window &&
                                 !ready_->verify && ready_->cost == 0 && !slim_flat_only;
        std::array<Sirit::Id, 4> dword_vars{};
        Sirit::Id hi_var{};
        Sirit::Id vec0_var{};
        Sirit::Id vec1_var{};
        std::array<Sirit::Id, 4> window_vars{};
        if (fast && !slim_flat_only) {
            const auto fn_vec_ptr = Ptr(spv::StorageClass::Function, vec4_type);
            vec0_var = module_.AddLocalVariable(fn_vec_ptr, spv::StorageClass::Function);
            vec1_var = module_.AddLocalVariable(fn_vec_ptr, spv::StorageClass::Function);
        } else if (!fast) {
            for (auto& var : dword_vars) {
                var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
            }
            hi_var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
        }
        if (lazy_window) {
            for (auto& var : window_vars) {
                var = module_.AddLocalVariable(fn_u32_ptr, spv::StorageClass::Function);
            }
        }
        if (ready_->flat_roots && !slim_flat_only) {
            module_.OpStore(flat_vec_var, zero_vec);
            module_.OpStore(flat_hit_var, ConstBool(false));
        }
        if (fast && !slim_flat_only) {
            module_.OpStore(vec0_var, zero_vec);
            module_.OpStore(vec1_var, zero_vec);
        } else if (!fast) {
            for (const auto& var : dword_vars) {
                module_.OpStore(var, ConstU32(0));
            }
            module_.OpStore(hi_var, ConstU32(0));
        }
        if (lazy_window) {
            for (const auto& var : window_vars) {
                module_.OpStore(var, ConstU32(0));
            }
        }

        Sirit::Id dfmt{};
        Sirit::Id nfmt{};
        if (spec != nullptr) {
            dfmt = ConstU32(spec->dfmt);
            nfmt = ConstU32(spec->nfmt);
        } else {
            const auto has_override =
                module_.OpINotEqual(b1, override_fmt, ConstU32(0));
            dfmt = select_u32(has_override, bits(override_fmt, 0, 8), bits(v[3], 15, 4));
            nfmt = select_u32(has_override, bits(override_fmt, 8, 8), bits(v[3], 12, 3));
        }

        std::array<Sirit::Id, 4> width{};
        std::array<Sirit::Id, 4> component_offset{};
        Sirit::Id total{};
        Sirit::Id dwords{};
        if (spec != nullptr) {
            u32 sum = 0;
            for (u32 c = 0; c < 4; ++c) {
                const u32 w = ReadyTypedWidth(spec->dfmt, c);
                width[c] = ConstU32(w);
                component_offset[c] = ConstU32(sum);
                sum += w;
            }
            total = ConstU32(sum);
            dwords = ConstU32((sum + 31u) / 32u);
        } else {
            const auto layout = module_.OpFunctionCall(uvec4, ready_typed_layout_fn_, v[3],
                                                       override_fmt);
            Sirit::Id sum = ConstU32(0);
            for (u32 c = 0; c < 4; ++c) {
                width[c] = module_.OpCompositeExtract(u32_type, layout, c);
                component_offset[c] = sum;
                sum = module_.OpIAdd(u32_type, sum, width[c]);
            }
            total = sum;
            dwords = module_.OpShiftRightLogical(
                u32_type, module_.OpIAdd(u32_type, total, ConstU32(31)), ConstU32(5));
        }
        const auto base = module_.OpIAdd(u64_type, ReadyPointer(v[0], bits(v[1], 0, 8)), offset);

        // One 16-byte-aligned chunk of the element (two when it starts past the last 16 bytes the
        // element needs): the window holds every dword the element can touch. `readable` gates
        // both reads, so an out-of-range element is all zero. The second read's condition is a
        // uniform branch for a typed buffer load (V# base plus the instruction's offset); a
        // pulled vertex takes the branch per vertex.
        const auto chunk = module_.OpBitwiseAnd(u64_type, base, ConstU64(~u64{15}));
        const auto low = module_.OpIMul(
            u32_type,
            module_.OpUConvert(u32_type, module_.OpBitwiseAnd(u64_type, base, ConstU64(15))),
            ConstU32(8));
        const auto crosses = module_.OpUGreaterThan(
            b1, module_.OpIAdd(u32_type, low, total), ConstU32(128));
        const auto normal_window = [&] {
            module_.OpStore(vec0_var, ReadyReadVec(chunk));
            const auto next_label = module_.OpLabel();
            const auto next_merge = module_.OpLabel();
            module_.OpSelectionMerge(next_merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(crosses, next_label, next_merge);
            module_.AddLabel(next_label);
            module_.OpStore(vec1_var, ReadyReadVec(module_.OpIAdd(u64_type, chunk,
                                                                 ConstU64(16))));
            module_.OpBranch(next_merge);
            module_.AddLabel(next_merge);
        };
        const auto window_words = [&] {
            const auto low_vec = module_.OpLoad(vec4_type, vec0_var);
            const auto high_vec = module_.OpLoad(vec4_type, vec1_var);
            std::array<Sirit::Id, 8> window{};
            for (u32 k = 0; k < 4; ++k) {
                window[k] = module_.OpCompositeExtract(u32_type, low_vec, k);
                window[4 + k] = module_.OpCompositeExtract(u32_type, high_vec, k);
            }
            // dword `i` of the element is bits [32i, 32i+32) of the window at its chunk offset:
            // the dword at (element & 15) / 4 plus i, funneled by the byte offset.
            const auto q = module_.OpBitwiseAnd(
                u32_type,
                module_.OpShiftRightLogical(
                    u32_type, module_.OpUConvert(u32_type, base), ConstU32(2)),
                ConstU32(3));
            const auto shift = module_.OpBitwiseAnd(u32_type, low, ConstU32(31));
            const auto aligned = eq(shift, 0);
            const auto back = module_.OpBitwiseAnd(
                u32_type, module_.OpISub(u32_type, ConstU32(32), shift), ConstU32(31));
            const auto pick = [&](u32 k) {
                Sirit::Id value = window[k];
                for (u32 j = 1; j < 4; ++j) {
                    value = select_u32(eq(q, j), window[k + j], value);
                }
                return value;
            };
            std::array<Sirit::Id, 4> words{};
            for (u32 i = 0; i < 4; ++i) {
                const auto lo = pick(i);
                const auto hi = pick(i + 1);
                const auto joined = module_.OpBitwiseOr(
                    u32_type, module_.OpShiftRightLogical(u32_type, lo, shift),
                    module_.OpShiftLeftLogical(u32_type, hi, back));
                words[i] = select_u32(aligned, lo, joined);
            }
            return words;
        };
        const auto store_window = [&] {
            const auto words = window_words();
            for (u32 i = 0; i < 4; ++i) {
                module_.OpStore(window_vars[i], words[i]);
            }
        };
        const auto read_window = [&] {
            if (slim_flat_only) {
                // BB_V2_READY_SLIM_6MRT: under flat_only, drop the page-table window fallback and
                // branches; an out-of-range, unaligned or unresolved read selects the zero page.
                const auto flat_address = module_.OpIAdd(u64_type, flat_base, offset);
                const auto flat_aligned = module_.OpIEqual(
                    b1, module_.OpBitwiseAnd(u64_type, flat_address, ConstU64(3)), ConstU64(0));
                u32 load_dwords = 4u;
                if (spec != nullptr) {
                    u32 sum_bits = 0;
                    for (u32 c = 0; c < 4; ++c) {
                        sum_bits += ReadyTypedWidth(spec->dfmt, c);
                    }
                    load_dwords = std::max<u32>(1u, (sum_bits + 31u) / 32u);
                }
                const u32 load_bytes = load_dwords == 1u ? 4u : (load_dwords == 2u ? 8u : 16u);
                const auto flat_tail = module_.OpULessThanEqual(
                    b1, module_.OpIAdd(u64_type, offset, ConstU64(load_bytes)),
                    module_.OpUConvert(u64_type, buffer_size));
                const auto flat_ok = module_.OpLogicalAnd(
                    b1, readable,
                    module_.OpLogicalAnd(b1, module_.OpINotEqual(b1, flat_base, ConstU64(0)),
                                         module_.OpLogicalAnd(b1, flat_aligned, flat_tail)));
                const auto zero = ReadyPointer(ReadyPushWord(8), ReadyPushWord(9));
                const auto safe_addr = module_.OpSelect(u64_type, flat_ok, flat_address, zero);
                std::array<Sirit::Id, 4> words{ConstU32(0), ConstU32(0), ConstU32(0),
                                               ConstU32(0)};
                if (load_dwords == 1u) {
                    words[0] = ReadyBdaLoad(u32_type, safe_addr, 4u);
                } else if (load_dwords == 2u) {
                    const auto v2 = ReadyBdaLoad(Vec(u32_type, 2), safe_addr, 4u);
                    words[0] = module_.OpCompositeExtract(u32_type, v2, 0);
                    words[1] = module_.OpCompositeExtract(u32_type, v2, 1);
                } else {
                    const auto v4 = ReadyBdaLoad(vec4_type, safe_addr, 4u);
                    for (u32 i = 0; i < 4; ++i) {
                        words[i] = module_.OpCompositeExtract(u32_type, v4, i);
                    }
                }
                return words;
            }
            const auto read_label = module_.OpLabel();
            const auto guard_merge = module_.OpLabel();
            module_.OpSelectionMerge(guard_merge, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(readable, read_label, guard_merge);
            module_.AddLabel(read_label);
            if (ready_->flat_roots) {
                // BB_V2_READY_FLAT_ROOTS: the element's 16 bytes straight from the V#'s resolved
                // device address. The arm's own checks are the CPU's resolution (flat_base != 0),
                // a 4-byte-aligned element start and 16 bytes inside the V#'s GCN size, so this
                // load can never leave the range the CPU resolved. A pulled vertex passes a zero
                // base and keeps the page-table chunks.
                const auto flat_address = module_.OpIAdd(u64_type, flat_base, offset);
                const auto flat_aligned = module_.OpIEqual(
                    b1, module_.OpBitwiseAnd(u64_type, flat_address, ConstU64(3)),
                    ConstU64(0));
                const auto flat_tail = module_.OpULessThanEqual(
                    b1, module_.OpIAdd(u64_type, offset, ConstU64(16)),
                    module_.OpUConvert(u64_type, buffer_size));
                const auto flat_ok = module_.OpLogicalAnd(
                    b1, module_.OpINotEqual(b1, flat_base, ConstU64(0)),
                    module_.OpLogicalAnd(b1, flat_aligned, flat_tail));
                const auto flat_label = module_.OpLabel();
                const auto chunk_label = module_.OpLabel();
                const auto inner_merge = module_.OpLabel();
                module_.OpSelectionMerge(inner_merge, spv::SelectionControlMask::MaskNone);
                module_.OpBranchConditional(flat_ok, flat_label, chunk_label);
                module_.AddLabel(flat_label);
                module_.OpStore(
                    flat_vec_var,
                    ReadyBdaLoad(vec4_type, flat_address, 4u));
                module_.OpStore(flat_hit_var, ConstBool(true));
                if (ready_->verify) {
                    normal_window(); // the page-table bytes the flat window is checked against
                }
                module_.OpBranch(inner_merge);
                module_.AddLabel(chunk_label);
                normal_window();
                if (lazy_window) {
                    store_window();
                }
                module_.OpBranch(inner_merge);
                module_.AddLabel(inner_merge);
            } else {
                normal_window();
                if (lazy_window) {
                    store_window();
                }
            }
            module_.OpBranch(guard_merge);
            module_.AddLabel(guard_merge);
            std::array<Sirit::Id, 4> words{};
            if (lazy_window) {
                for (u32 i = 0; i < 4; ++i) {
                    words[i] = module_.OpLoad(u32_type, window_vars[i]);
                }
            } else {
                words = window_words();
            }
            if (ready_->flat_roots) {
                const auto hit = module_.OpLoad(b1, flat_hit_var);
                const auto flat_vec = module_.OpLoad(vec4_type, flat_vec_var);
                std::array<Sirit::Id, 4> selected{};
                Sirit::Id mismatch{};
                for (u32 i = 0; i < 4; ++i) {
                    const auto flat_word = module_.OpCompositeExtract(u32_type, flat_vec, i);
                    if (ready_->verify) {
                        const auto used = module_.OpULessThan(b1, ConstU32(i), dwords);
                        const auto differs = module_.OpLogicalAnd(
                            b1, used, module_.OpINotEqual(b1, flat_word, words[i]));
                        mismatch = i == 0 ? differs : module_.OpLogicalOr(b1, mismatch, differs);
                    }
                    selected[i] = select_u32(hit, flat_word, words[i]);
                }
                if (ready_->verify) {
                    const auto differs = module_.OpLogicalAnd(b1, hit, mismatch);
                    ReadyFlatMismatch(differs);
                }
                words = selected;
            }
            return words;
        };
        // One dword of the element, unaligned when the element is (8- and 16-bit formats): the
        // second aligned read translates its own page.
        const auto read_dword = [&](Sirit::Id address) {
            const auto aligned = module_.OpBitwiseAnd(u64_type, address, ConstU64(~u64{3}));
            const auto shift = module_.OpIMul(
                u32_type,
                module_.OpBitwiseAnd(u32_type, module_.OpUConvert(u32_type, address), ConstU32(3)),
                ConstU32(8));
            const auto low = module_.OpFunctionCall(u32_type, ready_read_fn_, aligned);
            module_.OpStore(hi_var, ConstU32(0));
            const auto unaligned = module_.OpINotEqual(b1, shift, ConstU32(0));
            const auto then_label = module_.OpLabel();
            const auto merge_label = module_.OpLabel();
            module_.OpSelectionMerge(merge_label, spv::SelectionControlMask::MaskNone);
            module_.OpBranchConditional(unaligned, then_label, merge_label);
            module_.AddLabel(then_label);
            module_.OpStore(hi_var, module_.OpFunctionCall(
                                        u32_type, ready_read_fn_,
                                        module_.OpIAdd(u64_type, aligned, ConstU64(4))));
            module_.OpBranch(merge_label);
            module_.AddLabel(merge_label);
            const auto high = module_.OpLoad(u32_type, hi_var);
            const auto combined = module_.OpBitwiseOr(
                u32_type, module_.OpShiftRightLogical(u32_type, low, shift),
                module_.OpShiftLeftLogical(
                    u32_type, high, module_.OpISub(u32_type, ConstU32(32), shift)));
            return select_u32(unaligned, combined, low);
        };
        std::array<Sirit::Id, 4> d{};
        if (fast) {
            d = read_window();
        } else {
            // Nested selections: dword i is read only when the element is readable and has it.
            std::array<Sirit::Id, 4> merges{};
            for (u32 i = 0; i < 4; ++i) {
                const auto has_dword = i == 0
                                           ? readable
                                           : module_.OpLogicalAnd(
                                                 b1, readable,
                                                 module_.OpUGreaterThan(b1, dwords,
                                                                        ConstU32(i)));
                const auto then_label = module_.OpLabel();
                merges[i] = module_.OpLabel();
                module_.OpSelectionMerge(merges[i], spv::SelectionControlMask::MaskNone);
                module_.OpBranchConditional(has_dword, then_label, merges[i]);
                module_.AddLabel(then_label);
                module_.OpStore(dword_vars[i],
                                read_dword(module_.OpIAdd(u64_type, base, ConstU64(u64(i) * 4))));
            }
            for (u32 i = 4; i-- > 0;) {
                module_.OpBranch(merges[i]);
                module_.AddLabel(merges[i]);
            }
            for (u32 i = 0; i < 4; ++i) {
                d[i] = module_.OpLoad(u32_type, dword_vars[i]);
            }
        }

        const auto as_bits = [&](Sirit::Id f) { return module_.OpBitcast(u32_type, f); };
        // A packed small float (10_11_11 with the float number format): 5 exponent bits, no sign.
        const auto small_float = [&](Sirit::Id raw, u32 mantissa) {
            const auto e = module_.OpShiftRightLogical(u32_type, raw, ConstU32(mantissa));
            const auto m = module_.OpBitwiseAnd(u32_type, raw, ConstU32((1u << mantissa) - 1));
            const auto m_shift =
                module_.OpShiftLeftLogical(u32_type, m, ConstU32(23 - mantissa));
            const auto normal = module_.OpBitwiseOr(
                u32_type,
                module_.OpShiftLeftLogical(u32_type,
                                           module_.OpIAdd(u32_type, e, ConstU32(112)),
                                           ConstU32(23)),
                m_shift);
            const auto denormal = as_bits(module_.OpFMul(
                f32_type, module_.OpConvertUToF(f32_type, m),
                ConstF32(1.0f / float(1u << (14 + mantissa)))));
            const auto special = module_.OpBitwiseOr(u32_type, ConstU32(0x7F800000u), m_shift);
            return select_u32(eq(e, 0), denormal,
                              select_u32(eq(e, 31), special, normal));
        };
        const auto sext_bits = [&](Sirit::Id raw, u32 w) {
            const u32 pad = 32 - w;
            return module_.OpShiftRightArithmetic(
                i32_type,
                module_.OpBitcast(i32_type,
                                  module_.OpShiftLeftLogical(u32_type, raw, ConstU32(pad))),
                ConstU32(pad));
        };
        const auto sext_f = [&](Sirit::Id sext_i) { return module_.OpConvertSToF(f32_type, sext_i); };
        const bool spec_int_class =
            spec != nullptr && (spec->nfmt == 4 || spec->nfmt == 5 ||
                                (spec->nfmt == 7 && spec->dfmt == 1));
        const auto int_class = spec != nullptr
            ? ConstBool(spec_int_class)
            : module_.OpLogicalOr(
                  b1, eq(nfmt, 4),
                  module_.OpLogicalOr(b1, eq(nfmt, 5),
                                      module_.OpLogicalAnd(b1, eq(nfmt, 7), eq(dfmt, 1))));

        std::array<Sirit::Id, 4> comp{};
        for (u32 c = 0; c < 4; ++c) {
            const auto dword_index =
                module_.OpShiftRightLogical(u32_type, component_offset[c], ConstU32(5));
            const auto shift =
                module_.OpBitwiseAnd(u32_type, component_offset[c], ConstU32(31));
            Sirit::Id source = d[0];
            for (u32 i = 1; i < 4; ++i) {
                source = select_u32(eq(dword_index, i), d[i], source);
            }
            if (spec != nullptr) {
                const u32 w = ReadyTypedWidth(spec->dfmt, c);
                if (w == 0) {
                    const auto absent_w = spec->vertex_defaults
                        ? (spec_int_class ? ConstU32(1) : ConstU32(0x3F800000u))
                        : ConstU32(0);
                    comp[c] = c == 3 ? absent_w : ConstU32(0);
                    continue;
                }
                const u32 mask = w >= 32 ? ~0u : ((1u << w) - 1u);
                const auto raw = module_.OpBitwiseAnd(
                    u32_type,
                    module_.OpShiftRightLogical(u32_type, source, shift),
                    ConstU32(mask));
                Sirit::Id value = raw;
                switch (spec->nfmt) {
                case 0: // Unorm: raw / (2^w - 1)
                    value = as_bits(module_.OpFDiv(
                        f32_type, module_.OpConvertUToF(f32_type, raw),
                        module_.OpConvertUToF(f32_type, ConstU32(mask))));
                    break;
                case 1: { // Snorm: max(sext / (2^(w-1) - 1), -1)
                    const auto sext_i = sext_bits(raw, w);
                    value = as_bits(module_.OpFMax(
                        f32_type,
                        module_.OpFDiv(f32_type, sext_f(sext_i),
                                       module_.OpConvertUToF(
                                           f32_type, ConstU32(mask >> 1))),
                        ConstF32(-1.0f)));
                    break;
                }
                case 2: // Uscaled: the numeric value as float (the Vulkan remap reads uint)
                    value = as_bits(module_.OpConvertUToF(f32_type, raw));
                    break;
                case 3: // Sscaled: the signed numeric value as float (the remap reads sint)
                    value = as_bits(sext_f(sext_bits(raw, w)));
                    break;
                case 4: // Uint
                    break;
                case 5: // Sint
                    value = module_.OpBitcast(u32_type, sext_bits(raw, w));
                    break;
                case 6: { // SnormNz: (2 * sext + 1) / (2^w - 1); wider descriptors read sint
                    const auto sext_i = sext_bits(raw, w);
                    if (w == 8 || w == 16) {
                        const auto odd = module_.OpIAdd(
                            i32_type,
                            module_.OpIMul(i32_type, sext_i, ConstInt(i32_type, 2)),
                            ConstInt(i32_type, 1));
                        value = as_bits(module_.OpFDiv(
                            f32_type, sext_f(odd),
                            module_.OpConvertUToF(f32_type, ConstU32(mask))));
                    } else {
                        value = module_.OpBitcast(u32_type, sext_i);
                    }
                    break;
                }
                case 7: // Float: a half, the packed 10/11-bit form, or the raw dword bits
                    if (w == 16) {
                        value = as_bits(module_.OpCompositeExtract(
                            f32_type,
                            module_.OpUnpackHalf2x16(Vec(f32_type, 2), raw), 0));
                    } else if (w == 11) {
                        value = small_float(raw, 6);
                    } else if (w == 10) {
                        value = small_float(raw, 5);
                    }
                    break;
                default:
                    break;
                }
                comp[c] = value;
                continue;
            }
            const auto w = width[c];
            const auto full = module_.OpUGreaterThanEqual(b1, w, ConstU32(32));
            const auto safe_w =
                select_u32(full, ConstU32(31), select_u32(eq(w, 0), ConstU32(1), w));
            const auto mask = select_u32(
                full, ConstU32(~0u),
                module_.OpISub(u32_type,
                               module_.OpShiftLeftLogical(u32_type, ConstU32(1), safe_w),
                               ConstU32(1)));
            const auto raw = module_.OpBitwiseAnd(
                u32_type, module_.OpShiftRightLogical(u32_type, source, shift), mask);
            const auto pad = select_u32(full, ConstU32(0),
                                        module_.OpISub(u32_type, ConstU32(32), safe_w));
            const auto sext_i = module_.OpShiftRightArithmetic(
                i32_type,
                module_.OpBitcast(i32_type,
                                  module_.OpShiftLeftLogical(u32_type, raw, pad)),
                pad);
            const auto sext = module_.OpBitcast(u32_type, sext_i);
            const auto raw_f = module_.OpConvertUToF(f32_type, raw);
            const auto snorm_max = module_.OpConvertUToF(
                f32_type, module_.OpShiftRightLogical(u32_type, mask, ConstU32(1)));
            const auto unorm = as_bits(module_.OpFDiv(
                f32_type, raw_f, module_.OpConvertUToF(f32_type, mask)));
            const auto snorm = as_bits(module_.OpFMax(
                f32_type, module_.OpFDiv(f32_type, sext_f(sext_i), snorm_max), ConstF32(-1.0f)));
            // SnormNz: (2 * sext + 1) / max, the old path's Sint8ToSnormNz/Sint16ToSnormNz
            // (spirv_buffer_format.cpp). max is 2^w - 1, which is exactly the component mask
            // converted here; only 8- and 16-bit components have that conversion.
            const auto snorm_nz_odd = module_.OpIAdd(
                i32_type, module_.OpIMul(i32_type, sext_i, ConstInt(i32_type, 2)),
                ConstInt(i32_type, 1));
            const auto snorm_nz = as_bits(module_.OpFDiv(
                f32_type, sext_f(snorm_nz_odd),
                module_.OpConvertUToF(f32_type, mask)));
            const auto half = as_bits(module_.OpCompositeExtract(
                f32_type, module_.OpUnpackHalf2x16(Vec(f32_type, 2), raw), 0));
            const auto float_value =
                select_u32(eq(w, 16), half,
                           select_u32(eq(w, 11), small_float(raw, 6),
                                      select_u32(eq(w, 10), small_float(raw, 5), raw)));
            Sirit::Id value = raw; // uint, and the 8-bit "float" passing its bits as uint
            value = select_u32(eq(nfmt, 0), unorm, value);
            value = select_u32(eq(nfmt, 1), snorm, value);
            value = select_u32(eq(nfmt, 2), as_bits(raw_f), value);
            value = select_u32(eq(nfmt, 3), as_bits(sext_f(sext_i)), value);
            value = select_u32(eq(nfmt, 5), sext, value);
            // A wider SnormNz descriptor was a signed integer in the old path's remap; the
            // 8/16-bit one takes the SnormNz conversion on top of it.
            value = select_u32(eq(nfmt, 6), sext, value);
            value = select_u32(
                module_.OpLogicalAnd(
                    b1, eq(nfmt, 6),
                    module_.OpLogicalOr(b1, eq(w, 8), eq(w, 16))),
                snorm_nz, value);
            value = select_u32(
                module_.OpLogicalAnd(b1, eq(nfmt, 7),
                                     module_.OpINotEqual(b1, w, ConstU32(8))),
                float_value, value);
            // A component the format lacks reads as zero for a typed read; the vertex input's
            // default is (0, 0, 0, 1) (an integer 1 for the integer classes).
            const auto absent_w = select_u32(
                vertex_defaults_arg,
                select_u32(int_class, ConstU32(1), ConstU32(0x3F800000u)), ConstU32(0));
            const auto absent = c == 3 ? absent_w : ConstU32(0);
            comp[c] = select_u32(eq(w, 0), absent, value);
        }
        // DST_SEL: 0/2/3 zero, 1 the float one, 4..7 a component. A specialized element folds
        // the selects into direct component references and constants.
        std::array<Sirit::Id, 4> out{};
        for (u32 k = 0; k < 4; ++k) {
            if (spec != nullptr && !spec->dynamic_dst_sel) {
                const u32 sel = (spec->dst_sel >> (3 * k)) & 7u;
                out[k] = sel == 1 ? ConstU32(0x3F800000u)
                         : sel >= 4 ? comp[sel - 4]
                                    : ConstU32(0);
                continue;
            }
            const auto sel = bits(dst_sel_arg, 3 * k, 3);
            Sirit::Id value = ConstU32(0);
            value = select_u32(eq(sel, 1), ConstU32(0x3F800000u), value);
            for (u32 c = 0; c < 4; ++c) {
                value = select_u32(eq(sel, 4 + c), comp[c], value);
            }
            out[k] = value;
        }
        (void)vertex_defaults_arg;
        module_.OpReturnValue(module_.OpCompositeConstruct(uvec4, out[0], out[1], out[2], out[3]));
        module_.OpFunctionEnd();
    }
}

Sirit::Id Builder::ReadyTypedLayoutCall(Sirit::Id v3, Sirit::Id override_fmt) {
    if (ready_typed_layout_fn_.value == 0) {
        Fail("ready_typed", "typed layout decoder not declared");
        return {};
    }
    return module_.OpFunctionCall(Vec(T(Basic::U32), 4), ready_typed_layout_fn_, v3,
                                  override_fmt);
}

Sirit::Id Builder::ReadyTypedElement(const std::array<Sirit::Id, 4>& sharp, Sirit::Id offset,
                                     Sirit::Id readable, Sirit::Id override_fmt,
                                     Sirit::Id dst_sel, bool vertex_defaults,
                                     Sirit::Id flat_base_bda, Sirit::Id buffer_size,
                                     const ReadyTypedFormat* spec) {
    Sirit::Id function{};
    if (spec != nullptr && ready_ != nullptr && ready_->typed_spec) {
        for (const auto& entry : ready_typed_spec_fns_) {
            if (entry.first == spec->Key()) {
                function = entry.second;
                break;
            }
        }
    }
    if (function.value == 0) {
        function = ready_typed_element_fn_;
    }
    if (function.value == 0) {
        Fail("ready_typed", "typed element decoder not declared");
        return {};
    }
    const auto vec4 = Vec(T(Basic::U32), 4);
    std::vector<Sirit::Id> args{sharp[0], sharp[1], sharp[2], sharp[3], offset, readable,
                                override_fmt, dst_sel, ConstBool(vertex_defaults)};
    if (ready_->flat_roots) {
        // The decoder reads its V# base and byte size only when the flat row can supply them;
        // the flag-off module keeps the old call (and its cache bytes).
        args.push_back(flat_base_bda.value != 0 ? flat_base_bda : ConstU64(0));
        args.push_back(buffer_size.value != 0 ? buffer_size : ConstU32(0));
    }
    return module_.OpFunctionCall(vec4, function, args);
}

bool ReadyTypedFormatDecodable(const Plan::BufferFormat& format) {
    if (!Plan::FormatSupported(format)) {
        return false;
    }
    // MTBUF's nfmt field is three bits, so only 0..7 occur. 6 (SnormNz) stays on the old path
    // for a typed instruction even though the shared decoder now lowers it for the formatted
    // MUBUF path: the typed admission is kept conservative until a run covers its values.
    if (format.raw_nfmt == 6) {
        return false;
    }
    switch (format.num_conversion) {
    case Gcn::NumberConversion::None:
    case Gcn::NumberConversion::UintToUscaled:
    case Gcn::NumberConversion::SintToSscaled:
    case Gcn::NumberConversion::Uint32ToUnorm:
        return true;
    default:
        return false;
    }
}

Sirit::Id Builder::ReadyTypedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                  const Plan::BufferFormat& format, u32 element_bytes) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot == Plan::NoSlot || slot >= plan_.resources.size()) {
        Fail("ready_dynamic", "typed load has no V# plan slot");
        return {};
    }
    const auto args = program_.Args(inst);
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg + 4u > args.size()) {
        Fail("ready_descriptor", "typed load has no four-word V# operand");
        return {};
    }
    // As ReadyLoad: the V# operands are the SSA values the instruction carries (a nested SRT
    // chain is already dereferenced), the 40-bit base, STRIDE and the GCN size.
    const auto d0 = AsU32(Value(args[mem.resource_arg]));
    const auto d1 = AsU32(Value(args[mem.resource_arg + 1]));
    const auto records = AsU32(Value(args[mem.resource_arg + 2]));
    const auto d3 = AsU32(Value(args[mem.resource_arg + 3]));
    const auto stride = module_.OpBitFieldUExtract(u32_type, d1, ConstU32(16), ConstU32(14));
    const auto size = module_.OpSelect(u32_type, module_.OpIEqual(b1, stride, ConstU32(0)),
                                       records,
                                       module_.OpIMul(u32_type, records, stride));
    // The byte address is the one the formatted path forms: the instruction offset, soffset,
    // offen/addr64 and index*stride over the V# base (BufferAddress).
    const auto offset = BufferAddress(inst, mem);
    const auto in_range = module_.OpULessThanEqual(
        b1,
        module_.OpIAdd(u64_type, module_.OpUConvert(u64_type, offset), ConstU64(element_bytes)),
        module_.OpUConvert(u64_type, size));
    const u32 swizzle = u32(format.swizzle.array[0]) | (u32(format.swizzle.array[1]) << 3) |
                        (u32(format.swizzle.array[2]) << 6) | (u32(format.swizzle.array[3]) << 9);
    const auto override_fmt = ConstU32(u32(format.raw_dfmt) | (u32(format.raw_nfmt) << 8));
    // BB_V2_READY_TYPED_SPEC: the instruction's format is translation-time state, so the
    // element decoder can be the module's specialized one.
    ReadyTypedFormat spec;
    const bool spec_ok = ready_->typed_spec && ReadyTypedFormatForMem(inst.imm, spec);
    // BB_V2_READY_FLAT_ROOTS: the V#'s resolved device address, guarded by the same d0/base-high
    // tag the untyped load checks; the size stays the instruction's own GCN bound.
    Sirit::Id flat_base{};
    Sirit::Id flat_size = size;
    if (ready_->flat_roots) {
        const int ordinal = ReadyBufferOrdinal(slot);
        if (ordinal >= 0) {
            Sirit::Id flat_max{};
            flat_base = ReadyFlatBufferBda(u32(ordinal), d0, d1, &flat_max);
            flat_size = module_.OpSelect(u32_type, module_.OpULessThan(b1, flat_max, size),
                                         flat_max, size);
        }
    }
    return ReadyTypedElement({d0, d1, records, d3}, module_.OpUConvert(u64_type, offset),
                             in_range, override_fmt, ConstU32(swizzle), false, flat_base,
                             flat_size, spec_ok ? &spec : nullptr);
}

Sirit::Id Builder::ReadyFormattedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    const auto u32_type = T(Basic::U32);
    const auto u64_type = T(Basic::U64);
    const auto b1 = T(Basic::Bool);
    const u32 slot = plan_.node_slots[inst.imm];
    if (slot == Plan::NoSlot || slot >= plan_.resources.size()) {
        Fail("ready_dynamic", "formatted load has no V# plan slot");
        return {};
    }
    const auto args = program_.Args(inst);
    if (mem.resource_arg == Ir::NoArg || mem.resource_arg + 4u > args.size()) {
        Fail("ready_descriptor", "formatted load has no four-word V# operand");
        return {};
    }
    // As ReadyTypedLoad: the V# operands are the SSA values the instruction carries, the 40-bit
    // base, STRIDE and the GCN size. The format is not in the plan here: dfmt, nfmt and DST_SEL
    // are the descriptor's own word 3 (bits 15..18, 12..14 and 0..11), decoded per invocation.
    const auto d0 = AsU32(Value(args[mem.resource_arg]));
    const auto d1 = AsU32(Value(args[mem.resource_arg + 1]));
    const auto records = AsU32(Value(args[mem.resource_arg + 2]));
    const auto d3 = AsU32(Value(args[mem.resource_arg + 3]));
    const auto stride = module_.OpBitFieldUExtract(u32_type, d1, ConstU32(16), ConstU32(14));
    const auto size = module_.OpSelect(u32_type, module_.OpIEqual(b1, stride, ConstU32(0)),
                                       records,
                                       module_.OpIMul(u32_type, records, stride));
    const auto dfmt = module_.OpBitFieldUExtract(u32_type, d3, ConstU32(15), ConstU32(4));
    // BB_V2_READY_TYPED_SPEC: the V#'s format reached the plan and the stage key, so a module
    // selected for this draw can decode with constants; the generic decoder stays for a
    // dynamic resource or a format the plan did not resolve.
    ReadyTypedFormat spec;
    const bool spec_ok = ready_->typed_spec && ReadyTypedFormatForMem(inst.imm, spec);
    const auto select_u32 = [&](Sirit::Id cond, Sirit::Id a, Sirit::Id b) {
        return module_.OpSelect(u32_type, cond, a, b);
    };
    const auto eq_u32 = [&](Sirit::Id value, u32 constant) {
        return module_.OpIEqual(b1, value, ConstU32(constant));
    };
    const auto bits = [&](Sirit::Id value, u32 offset, u32 count) {
        return module_.OpBitFieldUExtract(u32_type, value, ConstU32(offset), ConstU32(count));
    };
    const auto pack_sel = [&](const std::array<Sirit::Id, 4>& field) {
        return module_.OpBitwiseOr(
            u32_type,
            module_.OpBitwiseOr(u32_type, field[0],
                                module_.OpShiftLeftLogical(u32_type, field[1], ConstU32(3))),
            module_.OpBitwiseOr(u32_type,
                                module_.OpShiftLeftLogical(u32_type, field[2], ConstU32(6)),
                                module_.OpShiftLeftLogical(u32_type, field[3], ConstU32(9))));
    };
    // The element's own format decides its size: the decoder's component widths, summed.
    Sirit::Id element_bytes{};
    Sirit::Id dst_sel{};
    Sirit::Id total_bits{};
    bool spec_format_ok = false;
    if (spec_ok) {
        u32 total = 0;
        for (u32 c = 0; c < 4; ++c) {
            total += ReadyTypedWidth(spec.dfmt, c);
        }
        spec_format_ok = total != 0;
        element_bytes = ConstU32((total + 7u) / 8u);
        dst_sel = ConstU32(spec.dst_sel);
    } else {
        const auto widths = ReadyTypedLayoutCall(d3, ConstU32(0));
        Sirit::Id sum = ConstU32(0);
        for (u32 c = 0; c < 4; ++c) {
            sum = module_.OpIAdd(u32_type, sum,
                                 module_.OpCompositeExtract(u32_type, widths, c));
        }
        total_bits = sum;
        element_bytes = module_.OpShiftRightLogical(u32_type, total_bits, ConstU32(3));
        std::array<Sirit::Id, 4> in{};
        for (u32 k = 0; k < 4; ++k) {
            in[k] = bits(module_.OpBitwiseAnd(u32_type, d3, ConstU32(0xFFFu)), 3 * k, 3);
        }
        // DST_SEL: the component order the old path's RemapSwizzle (gcn/formats.h) applies to the
        // raw descriptor. 11_11_10 and the 16-bit formats it shares a case with swap x and z,
        // 10_10_10_2 reverses all four, 4_4_4_4 rotates, and a single-channel format's Alpha select
        // names its one component (Alpha -> Red). Formats the v2 buffer path does not lower have
        // zero widths and read as zero, so their part of the table changes nothing.
        dst_sel = pack_sel(in);
        dst_sel = select_u32(eq_u32(dfmt, 8u), pack_sel({in[3], in[2], in[1], in[0]}), dst_sel);
        dst_sel = select_u32(
            module_.OpLogicalOr(b1, eq_u32(dfmt, 7u),
                                module_.OpLogicalOr(b1, eq_u32(dfmt, 16u), eq_u32(dfmt, 17u))),
            pack_sel({in[2], in[1], in[0], in[3]}), dst_sel);
        dst_sel = select_u32(eq_u32(dfmt, 19u), pack_sel({in[1], in[2], in[3], in[0]}), dst_sel);
        std::array<Sirit::Id, 4> alpha_to_red{};
        for (u32 k = 0; k < 4; ++k) {
            alpha_to_red[k] = select_u32(eq_u32(in[k], 7u), ConstU32(4), in[k]);
        }
        dst_sel = select_u32(
            module_.OpLogicalOr(b1, eq_u32(dfmt, 1u),
                                module_.OpLogicalOr(b1, eq_u32(dfmt, 2u), eq_u32(dfmt, 4u))),
            pack_sel(alpha_to_red), dst_sel);
    }
    // The byte address is the one the formatted path forms: the instruction offset, soffset,
    // offen/addr64 and index*stride over the V# base (BufferAddress).
    const auto offset = BufferAddress(inst, mem);
    // An undecoded format (dfmt 0 or one outside the width table) reads as zero; SnormNz
    // (nfmt 6) is decoded for the 8/16-bit widths where GCN defines it, and a sharp whose type
    // bits are not a buffer (gcn/sharps.h, bits 30..31) is the old frontend's null sharp: zero,
    // with no guest read.
    const auto format_ok = spec_ok
        ? module_.OpLogicalAnd(b1, ConstBool(spec_format_ok),
                               module_.OpIEqual(b1, bits(d3, 30, 2), ConstU32(0)))
        : module_.OpLogicalAnd(b1, module_.OpINotEqual(b1, total_bits, ConstU32(0)),
                               module_.OpIEqual(b1, bits(d3, 30, 2), ConstU32(0)));
    const auto in_range = module_.OpLogicalAnd(
        b1, format_ok,
        module_.OpULessThanEqual(
            b1, module_.OpIAdd(u64_type, module_.OpUConvert(u64_type, offset),
                               module_.OpUConvert(u64_type, element_bytes)),
            module_.OpUConvert(u64_type, size)));
    // BB_V2_READY_FLAT_ROOTS: the V#'s resolved device address, guarded by the same d0/base-high
    // tag the typed load checks; the size stays the instruction's own GCN bound.
    Sirit::Id flat_base{};
    Sirit::Id flat_size = size;
    if (ready_->flat_roots) {
        const int ordinal = ReadyBufferOrdinal(slot);
        if (ordinal >= 0) {
            Sirit::Id flat_max{};
            flat_base = ReadyFlatBufferBda(u32(ordinal), d0, d1, &flat_max);
            flat_size = module_.OpSelect(u32_type, module_.OpULessThan(b1, flat_max, size),
                                         flat_max, size);
        }
    }
    return ReadyTypedElement({d0, d1, records, d3},
                             module_.OpUConvert(u64_type, offset), in_range, ConstU32(0),
                             dst_sel, false, flat_base, flat_size, spec_ok ? &spec : nullptr);
}

} // namespace GcnV2::Spirv
