// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: formatted buffer loads and stores (BUFFER_*_FORMAT_* and
// MTBUF). The lowering mirrors the old frontend's LowerBufferFormatToRaw: the format's element
// is read as dwords, its components unpacked and number-converted, the destination select
// applied, and the instruction's component count taken as the result words; stores do the
// reverse. The stored footprint is the whole format element, exactly as the old path writes it.
#include <array>
#include <string>
#include <vector>

#include "shader/v2/spirv/spirv_builder.h"

#include "gcn/formats.h"

namespace GcnV2::Spirv {

namespace {

/// The fields of the packed formats: the bit offset and width of each component.
struct Layout {
    u32 components = 0;
    std::array<u32, 4> width{};
};

Layout LayoutOf(Gcn::DataFormat format) {
    switch (format) {
    case Gcn::DataFormat::Format8:
        return {.components = 1, .width = {8, 0, 0, 0}};
    case Gcn::DataFormat::Format8_8:
        return {.components = 2, .width = {8, 8, 0, 0}};
    case Gcn::DataFormat::Format8_8_8_8:
        return {.components = 4, .width = {8, 8, 8, 8}};
    case Gcn::DataFormat::Format16:
        return {.components = 1, .width = {16, 0, 0, 0}};
    case Gcn::DataFormat::Format16_16:
        return {.components = 2, .width = {16, 16, 0, 0}};
    case Gcn::DataFormat::Format16_16_16_16:
        return {.components = 4, .width = {16, 16, 16, 16}};
    case Gcn::DataFormat::Format10_11_11:
        return {.components = 3, .width = {11, 11, 10, 0}};
    case Gcn::DataFormat::Format2_10_10_10:
        return {.components = 4, .width = {10, 10, 10, 2}};
    case Gcn::DataFormat::Format32:
        return {.components = 1, .width = {32, 0, 0, 0}};
    case Gcn::DataFormat::Format32_32:
        return {.components = 2, .width = {32, 32, 0, 0}};
    case Gcn::DataFormat::Format32_32_32:
        return {.components = 3, .width = {32, 32, 32, 0}};
    case Gcn::DataFormat::Format32_32_32_32:
        return {.components = 4, .width = {32, 32, 32, 32}};
    default:
        return {};
    }
}

u32 FieldOffset(const Layout& layout, u32 component) {
    u32 offset = 0;
    for (u32 i = 0; i < component; ++i) {
        offset += layout.width[i];
    }
    return offset;
}

bool IsFloat16(Gcn::NumberFormat format) {
    return format == Gcn::NumberFormat::Float;
}

bool IsUnorm(Gcn::NumberFormat format) {
    return format == Gcn::NumberFormat::Unorm;
}

bool IsSnorm(Gcn::NumberFormat format) {
    return format == Gcn::NumberFormat::Snorm;
}

bool IsUint(Gcn::NumberFormat format) {
    return format == Gcn::NumberFormat::Uint;
}

bool IsSint(Gcn::NumberFormat format) {
    return format == Gcn::NumberFormat::Sint;
}

} // namespace

bool Builder::FormatOfMem(const Ir::Inst& inst, const Ir::MemInfo& mem,
                          Plan::BufferFormat& format, std::string& detail) {
    if ((mem.flags & Ir::MemTyped) != 0) {
        format = Plan::FormatOfInstruction(mem.dfmt, mem.nfmt);
        if (!format.valid) {
            detail = "typed buffer without a dfmt";
            return false;
        }
        return true;
    }
    if ((mem.flags & Ir::MemFormatted) == 0) {
        detail = "not a formatted buffer";
        return false;
    }
    const u32 slot =
        inst.imm < plan_.node_slots.size() ? plan_.node_slots[inst.imm] : Plan::NoSlot;
    if (slot == Plan::NoSlot || slot >= plan_.resources.size()) {
        detail = "formatted buffer with a dynamic V#";
        return false;
    }
    format = plan_.resources[slot].format;
    if (!format.valid) {
        // The V# is draw state: without the draw's sharp there is no format to compile for.
        detail = "formatted buffer without a V# format";
        return false;
    }
    return true;
}

Sirit::Id Builder::LoadSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                Sirit::Id byte_address, u32 bytes) {
    if (ready_ != nullptr) {
        return ReadyLoad(inst, mem, byte_address, bytes);
    }
    if (bytes >= 4) {
        return LoadWord(inst, mem, byte_address);
    }
    if (const u32 slot = MemSlot(inst); UsesTableBuffer(slot)) {
        return LoadTableSubDword(slot, byte_address, bytes);
    }
    const Sirit::Id aligned = module_.OpBitwiseAnd(T(Basic::U32), byte_address, ConstU32(~3u));
    const Sirit::Id word = LoadWord(inst, mem, aligned);
    const Sirit::Id shift = module_.OpIMul(
        T(Basic::U32),
        module_.OpBitwiseAnd(T(Basic::U32), byte_address, ConstU32(3u)), ConstU32(8));
    const u32 mask = bytes == 1 ? 0xFFu : 0xFFFFu;
    return module_.OpBitwiseAnd(
        T(Basic::U32), module_.OpShiftRightLogical(T(Basic::U32), word, shift), ConstU32(mask));
}

bool Builder::BeginExecGuard(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id& merge,
                             Sirit::Id* body_out, Sirit::Id* from_out) {
    return BeginStoreGuard(inst, mem, {}, merge, body_out, from_out);
}

bool Builder::BeginStoreGuard(const Ir::Inst& inst, const Ir::MemInfo& mem, Sirit::Id extra_cond,
                              Sirit::Id& merge, Sirit::Id* body_out, Sirit::Id* from_out) {
    merge = {};
    if (from_out != nullptr) {
        *from_out = {};
    }
    const bool has_exec = mem.exec_arg != Ir::NoArg;
    const bool has_extra = extra_cond.value != 0;
    if (!has_exec && !has_extra) {
        return true;
    }
    const auto args = program_.Args(inst);
    if (has_exec && mem.exec_arg >= args.size()) {
        return Fail("exec_mask", "buffer store without an EXEC operand");
    }
    if (current_block_ == Ir::NoBlock) {
        return Fail("exec_mask", "divergent store outside a block");
    }
    const Ir::Block& block = program_.blocks[current_block_];
    if (IsLoopHeader(block.cfg_block) &&
        controls_[block.cfg_block].loop_body_label.value == 0) {
        // Without a separate body label a guard would move OpLoopMerge off the back-edge
        // target. Refuse rather than leave a store that writes for the whole wave or past
        // the buffer end. Split headers retain their loop merge and can host this guard.
        if (has_exec) {
            return Fail("exec_mask", "divergent store in a loop header");
        }
        return Fail("table_loop_store", "table store in a loop header");
    }
    Sirit::Id cond = extra_cond;
    if (has_exec) {
        const Sirit::Id exec = AsU64(Value(args[mem.exec_arg]));
        const Sirit::Id lane = module_.OpUConvert(T(Basic::U64), SubgroupLane());
        const Sirit::Id bit = module_.OpBitwiseAnd(
            T(Basic::U64),
            module_.OpShiftRightLogical(T(Basic::U64), exec, lane), ConstU64(1));
        const Sirit::Id active = module_.OpINotEqual(T(Basic::Bool), bit, ConstU64(0));
        cond = has_extra ? module_.OpLogicalAnd(T(Basic::Bool), active, extra_cond) : active;
    }
    // The lane's branch goes from the label the block is at now: the CFG label, or the merge of
    // an earlier guard in the same block.
    if (from_out != nullptr) {
        *from_out = block_exit_labels_[current_block_].value != 0
                        ? block_exit_labels_[current_block_]
                        : CfgLabel(block.cfg_block);
    }
    const Sirit::Id body{module_.OpLabel()};
    if (body_out != nullptr) {
        *body_out = body;
    }
    merge = module_.OpLabel();
    module_.OpSelectionMerge(merge, spv::SelectionControlMask::MaskNone);
    module_.OpBranchConditional(cond, body, merge);
    AddLabel(body);
    block_exit_labels_[current_block_] = merge;
    return true;
}

void Builder::EndExecGuard(Sirit::Id merge) {
    if (merge.value != 0) {
        module_.OpBranch(merge);
        AddLabel(merge);
    }
}

Sirit::Id Builder::EndExecGuardValue(Sirit::Id merge, Sirit::Id body, Sirit::Id from,
                                     Sirit::Id value) {
    if (merge.value == 0) {
        return value;
    }
    module_.OpBranch(merge);
    AddLabel(merge);
    // A lane outside EXEC never ran the atomic; zero is the defined stand-in for its result
    // (the IR only uses the old value of a lane the instruction executed).
    return module_.OpPhi(T(Basic::U32), value, body, ConstU32(0), from);
}

bool Builder::StoreBufferDword(const Ir::Inst& inst, const Ir::MemInfo& mem,
                               Sirit::Id byte_address, Sirit::Id value) {
    if (const u32 slot = MemSlot(inst); UsesTableBuffer(slot)) {
        Sirit::Id in_range{};
        const Sirit::Id pointer =
            TableRangePointer(slot, byte_address, 4u, T(Basic::U32), in_range);
        if (pointer.value == 0) {
            return false;
        }
        Sirit::Id merge{};
        if (!BeginStoreGuard(inst, mem, in_range, merge)) {
            return false;
        }
        module_.OpStore(pointer, AsU32(value), spv::MemoryAccessMask::Aligned, 4u);
        EndExecGuard(merge);
        return true;
    }
    Sirit::Id merge{};
    if (!BeginExecGuard(inst, mem, merge)) {
        return false;
    }
    if (const u32 slot = MemSlot(inst); slot != Plan::NoSlot && PagedSlot(slot)) {
        // BB_LAYER_MEMORY: the slot is a page-table record, not a bound range.
        PagedStoreWord(slot, byte_address, AsU32(value),
                       compute_ != nullptr && compute_->is_buffer_copy_shader);
        EndExecGuard(merge);
        return true;
    }
    const Sirit::Id buffer = BufferForMem(inst, mem);
    const Sirit::Id index =
        module_.OpShiftRightLogical(T(Basic::U32), byte_address, ConstU32(2));
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0), index);
    module_.OpStore(pointer, AsU32(value));
    EndExecGuard(merge);
    return true;
}

bool Builder::StoreSubDword(const Ir::Inst& inst, const Ir::MemInfo& mem,
                            Sirit::Id byte_address, u32 bytes, Sirit::Id value) {
    if (bytes >= 4) {
        return StoreBufferDword(inst, mem, byte_address, value);
    }
    if (const u32 slot = MemSlot(inst); UsesTableBuffer(slot)) {
        const Sirit::Id element = T(bytes == 1 ? Basic::U8 : Basic::U16);
        module_.AddCapability(bytes == 1 ? spv::Capability::StorageBuffer8BitAccess
                                         : spv::Capability::StorageBuffer16BitAccess);
        module_.AddExtension(bytes == 1 ? "SPV_KHR_8bit_storage" : "SPV_KHR_16bit_storage");
        Sirit::Id in_range{};
        const Sirit::Id pointer =
            TableRangePointer(slot, byte_address, bytes, element, in_range);
        if (pointer.value == 0) {
            return false;
        }
        Sirit::Id merge{};
        if (!BeginStoreGuard(inst, mem, in_range, merge)) {
            return false;
        }
        module_.OpStore(pointer, module_.OpUConvert(element, AsU32(value)),
                        spv::MemoryAccessMask::Aligned, bytes);
        EndExecGuard(merge);
        return true;
    }
    Sirit::Id merge{};
    if (!BeginExecGuard(inst, mem, merge)) {
        return false;
    }
    // A view of the binding with the element width of the store: the byte/halfword written by
    // one lane is not read-modify-written, so the other lanes' bytes of the same dword survive.
    const Sirit::Id buffer = BufferForMemElements(inst, mem, bytes);
    const Sirit::Id element = T(bytes == 1 ? Basic::U8 : Basic::U16);
    const Sirit::Id index =
        bytes == 1 ? byte_address
                   : module_.OpShiftRightLogical(T(Basic::U32), byte_address, ConstU32(1));
    const Sirit::Id pointer =
        module_.OpAccessChain(Ptr(spv::StorageClass::StorageBuffer, element), buffer,
                              ConstU32(0), index);
    module_.OpStore(pointer, module_.OpUConvert(element, AsU32(value)));
    EndExecGuard(merge);
    return true;
}

Sirit::Id Builder::ReadComponentConversion(Sirit::Id value, Gcn::NumberConversion conversion) {
    switch (conversion) {
    case Gcn::NumberConversion::None:
        return value;
    case Gcn::NumberConversion::UintToUscaled:
        return NoteType(module_.OpConvertUToF(T(Basic::F32), AsU32(value)), T(Basic::F32));
    case Gcn::NumberConversion::SintToSscaled:
        return NoteType(module_.OpConvertSToF(T(Basic::F32), AsI32(value)), T(Basic::F32));
    case Gcn::NumberConversion::UnormToUbnorm:
        return NoteType(
            module_.OpFSub(T(Basic::F32),
                           module_.OpFMul(T(Basic::F32), AsF32(value), ConstF32(2.0f)),
                           ConstF32(1.0f)),
            T(Basic::F32));
    case Gcn::NumberConversion::Sint8ToSnormNz:
    case Gcn::NumberConversion::Sint16ToSnormNz: {
        const u32 max_value = conversion == Gcn::NumberConversion::Sint8ToSnormNz ? 255u : 65535u;
        // (2v + 1) / max: no value maps to zero.
        const Sirit::Id odd = module_.OpIAdd(
            T(Basic::U32),
            module_.OpIMul(T(Basic::U32), AsU32(value), ConstU32(2)), ConstU32(1));
        const Sirit::Id numerator =
            module_.OpConvertSToF(T(Basic::F32), AsI32(odd));
        return NoteType(module_.OpFDiv(T(Basic::F32), numerator, ConstF32(float(max_value))),
                        T(Basic::F32));
    }
    case Gcn::NumberConversion::Uint32ToUnorm: {
        const Sirit::Id as_float = module_.OpConvertUToF(T(Basic::F32), AsU32(value));
        return NoteType(
            module_.OpFDiv(T(Basic::F32), as_float, ConstF32(4294967295.0f)), T(Basic::F32));
    }
    case Gcn::NumberConversion::SrgbToNorm:
        break;
    }
    Fail("buffer_form", "number conversion " + std::to_string(u32(conversion)));
    return ConstF32(0.0f);
}

Sirit::Id Builder::WriteComponentConversion(Sirit::Id value, Gcn::NumberConversion conversion) {
    switch (conversion) {
    case Gcn::NumberConversion::None:
        return value;
    case Gcn::NumberConversion::UintToUscaled:
        return AsF32(NoteType(module_.OpConvertFToU(T(Basic::U32), AsF32(value)),
                              T(Basic::U32)));
    case Gcn::NumberConversion::SintToSscaled:
        return AsF32(NoteType(module_.OpConvertFToS(T(Basic::U32), AsF32(value)),
                              T(Basic::U32)));
    case Gcn::NumberConversion::UnormToUbnorm:
        return NoteType(
            module_.OpFDiv(
                T(Basic::F32),
                module_.OpFAdd(T(Basic::F32), AsF32(value), ConstF32(1.0f)), ConstF32(2.0f)),
            T(Basic::F32));
    case Gcn::NumberConversion::Sint8ToSnormNz:
    case Gcn::NumberConversion::Sint16ToSnormNz: {
        const float max_value =
            conversion == Gcn::NumberConversion::Sint8ToSnormNz ? 255.0f : 65535.0f;
        const Sirit::Id clamped = module_.OpFClamp(T(Basic::F32), AsF32(value), ConstF32(-1.0f),
                                                   ConstF32(1.0f));
        const Sirit::Id scaled =
            module_.OpFMul(T(Basic::F32), clamped, ConstF32(max_value));
        const Sirit::Id shifted = module_.OpFSub(T(Basic::F32), scaled, ConstF32(1.0f));
        return AsF32(NoteType(
            module_.OpConvertFToS(T(Basic::U32),
                                  module_.OpFDiv(T(Basic::F32), shifted, ConstF32(2.0f))),
            T(Basic::U32)));
    }
    case Gcn::NumberConversion::Uint32ToUnorm: {
        const Sirit::Id clamped = module_.OpFClamp(T(Basic::F32), AsF32(value), ConstF32(0.0f),
                                                   ConstF32(1.0f));
        const Sirit::Id scaled =
            module_.OpFMul(T(Basic::F32), clamped, ConstF32(4294967295.0f));
        return AsF32(NoteType(module_.OpConvertFToU(T(Basic::U32), scaled), T(Basic::U32)));
    }
    case Gcn::NumberConversion::SrgbToNorm:
        break;
    }
    Fail("buffer_form", "number conversion " + std::to_string(u32(conversion)));
    return ConstF32(0.0f);
}

Sirit::Id Builder::UfloatToF32(u32 mantissa_bits, Sirit::Id bits) {
    // Unsigned float, 5-bit exponent (M5): 15-bias, no infinities; 0 exponent is denormal,
    // 31 an all-ones mantissa. Mirrors the old backend's DefineUfloatM5ToFloat32.
    const Sirit::Id exponent = module_.OpBitFieldUExtract(
        T(Basic::U32), bits, ConstU32(mantissa_bits), ConstU32(5));
    const Sirit::Id mantissa =
        module_.OpBitFieldUExtract(T(Basic::U32), bits, ConstU32(0), ConstU32(mantissa_bits));
    const Sirit::Id mantissa_f = module_.OpConvertUToF(T(Basic::F32), mantissa);
    const Sirit::Id nonzero = module_.OpINotEqual(T(Basic::Bool), mantissa, ConstU32(0));
    const Sirit::Id a = NoteType(
        module_.OpSelect(T(Basic::F32), nonzero,
                         module_.OpFMul(T(Basic::F32),
                                        ConstF32(1.0f / float(1u << (14 + mantissa_bits))),
                                        mantissa_f),
                         ConstF32(0.0f)),
        T(Basic::F32));
    const Sirit::Id b = AsF32(NoteType(
        module_.OpBitwiseOr(T(Basic::U32), mantissa, ConstU32(0x7F800000u)), T(Basic::U32)));
    const Sirit::Id exponent_c = module_.OpISub(T(Basic::U32), exponent, ConstU32(15));
    const Sirit::Id scale_a = module_.OpFDiv(
        T(Basic::F32), ConstF32(1.0f),
        module_.OpConvertUToF(
            T(Basic::F32),
            module_.OpShiftLeftLogical(T(Basic::U32), ConstU32(1),
                                       module_.OpSNegate(T(Basic::U32), exponent_c))));
    const Sirit::Id scale_b = module_.OpConvertUToF(
        T(Basic::F32),
        module_.OpShiftLeftLogical(T(Basic::U32), ConstU32(1), exponent_c));
    const Sirit::Id negative = module_.OpSLessThan(T(Basic::Bool), exponent_c, ConstU32(0));
    const Sirit::Id scale = NoteType(
        module_.OpSelect(T(Basic::F32), negative, scale_a, scale_b), T(Basic::F32));
    const Sirit::Id c = NoteType(
        module_.OpFMul(
            T(Basic::F32), scale,
            module_.OpFAdd(T(Basic::F32), ConstF32(1.0f),
                           module_.OpFDiv(T(Basic::F32), mantissa_f,
                                          ConstF32(float(1u << mantissa_bits))))),
        T(Basic::F32));
    const Sirit::Id is_zero = module_.OpIEqual(T(Basic::Bool), exponent, ConstU32(0));
    const Sirit::Id is_special =
        module_.OpIEqual(T(Basic::Bool), exponent, ConstU32(31));
    return NoteType(module_.OpSelect(T(Basic::F32), is_zero, a,
                                     module_.OpSelect(T(Basic::F32), is_special, b, c)),
                    T(Basic::F32));
}

Sirit::Id Builder::F32ToUfloat(u32 mantissa_bits, Sirit::Id value) {
    // Mirrors DefineFloat32ToUfloatM5.
    const Sirit::Id raw = AsU32(value);
    const Sirit::Id exponent = AsI32(NoteType(
        module_.OpBitFieldSExtract(T(Basic::U32), raw, ConstU32(23), ConstU32(8)),
        T(Basic::U32)));
    const Sirit::Id sign = module_.OpBitFieldUExtract(T(Basic::U32), raw, ConstU32(31),
                                                      ConstU32(1));
    const Sirit::Id is_zero = module_.OpLogicalOr(
        T(Basic::Bool), module_.OpIEqual(T(Basic::Bool), raw, ConstU32(0)),
        module_.OpIEqual(T(Basic::Bool), sign, ConstU32(1)));
    const Sirit::Id is_nan = module_.OpIsNan(T(Basic::Bool), AsF32(value));
    const Sirit::Id is_inf = module_.OpIsInf(T(Basic::Bool), AsF32(value));
    const Sirit::Id is_denorm =
        module_.OpSLessThanEqual(T(Basic::Bool), exponent, ConstInt(T(Basic::I32), u32(-15)));

    const Sirit::Id denorm_mantissa = module_.OpConvertFToU(
        T(Basic::U32),
        module_.OpRoundEven(
            T(Basic::F32),
            module_.OpFMul(T(Basic::F32), AsF32(value),
                           ConstF32(float(1u << (mantissa_bits + 14))))));
    const Sirit::Id denorm_overflow = module_.OpINotEqual(
        T(Basic::Bool),
        module_.OpShiftRightLogical(T(Basic::U32), denorm_mantissa,
                                    ConstU32(mantissa_bits)),
        ConstU32(0));
    const Sirit::Id denorm = NoteType(
        module_.OpSelect(T(Basic::U32), denorm_overflow, ConstU32(1u << mantissa_bits),
                         denorm_mantissa),
        T(Basic::U32));

    const Sirit::Id norm_mantissa = module_.OpConvertFToU(
        T(Basic::U32),
        module_.OpRoundEven(
            T(Basic::F32),
            module_.OpLdexp(T(Basic::F32), AsF32(value),
                            module_.OpISub(T(Basic::I32),
                                           ConstInt(T(Basic::I32), mantissa_bits),
                                           exponent))));
    const Sirit::Id norm_overflow = module_.OpUGreaterThanEqual(
        T(Basic::Bool), norm_mantissa, ConstU32(2u << mantissa_bits));
    const Sirit::Id norm_final_mantissa = module_.OpBitwiseAnd(
        T(Basic::U32),
        module_.OpSelect(T(Basic::U32), norm_overflow,
                         module_.OpShiftRightLogical(T(Basic::U32), norm_mantissa, ConstU32(1)),
                         norm_mantissa),
        ConstU32((1u << mantissa_bits) - 1));
    const Sirit::Id norm_final_exponent = AsU32(NoteType(
        module_.OpBitcast(
            T(Basic::U32),
            module_.OpIAdd(
                T(Basic::I32),
                module_.OpSelect(T(Basic::I32), norm_overflow,
                                 module_.OpIAdd(T(Basic::I32), exponent,
                                                ConstInt(T(Basic::I32), 1)),
                                 exponent),
                ConstInt(T(Basic::I32), 15))),
        T(Basic::U32)));
    const Sirit::Id norm = module_.OpBitFieldInsert(T(Basic::U32), norm_final_mantissa,
                                                    norm_final_exponent,
                                                    ConstU32(mantissa_bits), ConstU32(5));
    return NoteType(
        module_.OpSelect(
            T(Basic::U32), is_zero, ConstU32(0),
            module_.OpSelect(
                T(Basic::U32), is_nan, ConstU32((31u << mantissa_bits) | 1u),
                module_.OpSelect(T(Basic::U32), is_inf, ConstU32(31u << mantissa_bits),
                                 module_.OpSelect(T(Basic::U32), is_denorm, denorm, norm)))),
        T(Basic::U32));
}

bool Builder::EmitReadyFormattedLoad(const Ir::Inst& inst, const Ir::MemInfo& mem) {
    // BB_V2_READY_FORMATTED: the V# the draw binds carries the format, so the module decodes
    // dfmt/nfmt and DST_SEL at run time and the lowering needs no translation-time format.
    if (mem.kind != Ir::MemKind::BufferLoad || (mem.flags & Ir::MemTyped) != 0 ||
        (mem.flags & Ir::MemTfe) != 0) {
        return Fail("ready_typed", "formatted load outside the Ready subset");
    }
    if (mem.words > 4) {
        return Fail("ready_typed", "formatted load with " + std::to_string(mem.words) + " words");
    }
    const Sirit::Id decoded = ReadyFormattedLoad(inst, mem);
    if (decoded.value == 0) {
        return false;
    }
    const std::vector<u32> results = MemResults(inst.imm);
    for (u32 word = 0; word < mem.words && word < 4; ++word) {
        if (word < results.size() && results[word] != Ir::NoValue) {
            SetValue(results[word], module_.OpCompositeExtract(T(Basic::U32), decoded, word),
                     T(Basic::U32));
        }
    }
    return true;
}

bool Builder::EmitFormattedBufferLoad(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                      const Plan::BufferFormat& format) {
    if (format.data_format == Gcn::DataFormat::FormatInvalid) {
        // The old frontend's null-sharp branch: a typed read of the zero format gives zeros and
        // touches no memory, so the V# need not be bound. The result words are raw dwords.
        const std::vector<u32> results = MemResults(inst.imm);
        for (u32 word = 0; word < mem.words && word < 4; ++word) {
            if (word < results.size() && results[word] != Ir::NoValue) {
                SetValue(results[word], ConstU32(0), T(Basic::U32));
            }
        }
        return true;
    }
    const Layout layout = LayoutOf(format.data_format);
    if (layout.components == 0) {
        return Fail("buffer_form", "unsupported data format");
    }
    if (ready_ != nullptr) {
        // BB_V2_READY_TYPED: the module reads the element through the guest page table and
        // decodes the instruction's dfmt/nfmt at run time (spirv_ready_typed.cpp), so one
        // module serves every draw of the program. A BUFFER_*_FORMAT_* load would need the V#'s
        // draw-state format; the Ready gate keeps refusing it.
        if ((mem.flags & Ir::MemTyped) == 0) {
            return Fail("ready_typed", "formatted buffer load without an instruction format");
        }
        if (mem.words > 4) {
            return Fail("ready_typed", "typed load with " + std::to_string(mem.words) + " words");
        }
        const u32 last = layout.components - 1;
        const u32 element_bytes = (FieldOffset(layout, last) + layout.width[last] + 7) / 8;
        const Sirit::Id decoded = ReadyTypedLoad(inst, mem, format, element_bytes);
        if (decoded.value == 0) {
            return false;
        }
        const std::vector<u32> results = MemResults(inst.imm);
        for (u32 word = 0; word < mem.words && word < 4; ++word) {
            if (word < results.size() && results[word] != Ir::NoValue) {
                SetValue(results[word],
                         module_.OpCompositeExtract(T(Basic::U32), decoded, word),
                         T(Basic::U32));
            }
        }
        return true;
    }
    const Sirit::Id address = BufferAddress(inst, mem);
    const auto word_at = [&](u32 word) {
        return word == 0 ? address : AddU32(address, ConstU32(word * 4));
    };
    const auto field = [&](Sirit::Id word, u32 component, bool sign) {
        return module_.OpBitFieldUExtract(
            T(Basic::U32), word, ConstU32(FieldOffset(layout, component)),
            ConstU32(layout.width[component]));
    };
    const auto signed_field = [&](Sirit::Id word, u32 component) {
        return module_.OpBitFieldSExtract(
            T(Basic::U32), word, ConstU32(FieldOffset(layout, component)),
            ConstU32(layout.width[component]));
    };
    const auto unpack4x8 = [&](Sirit::Id word) {
        return module_.OpUnpackUnorm4x8(Vec(T(Basic::F32), 4), word);
    };
    const auto unpack4x8_snorm = [&](Sirit::Id word) {
        return module_.OpUnpackSnorm4x8(Vec(T(Basic::F32), 4), word);
    };
    const auto unpack2x16 = [&](Sirit::Id word) {
        return module_.OpUnpackUnorm2x16(Vec(T(Basic::F32), 2), word);
    };
    const auto unpack2x16_snorm = [&](Sirit::Id word) {
        return module_.OpUnpackSnorm2x16(Vec(T(Basic::F32), 2), word);
    };
    const auto unpack2x16_half = [&](Sirit::Id word) {
        return module_.OpUnpackHalf2x16(Vec(T(Basic::F32), 2), word);
    };
    const auto extract_f32 = [&](Sirit::Id vector, u32 index) {
        return NoteType(module_.OpCompositeExtract(T(Basic::F32), vector, index), T(Basic::F32));
    };
    const auto int_bits = [&](Sirit::Id bits) { return AsF32(bits); };

    std::array<Sirit::Id, 4> raw{ConstF32(0.0f), ConstF32(0.0f), ConstF32(0.0f),
                                 ConstF32(0.0f)};
    const auto num = format.num_format;
    switch (format.data_format) {
    case Gcn::DataFormat::Format8: {
        const Sirit::Id word = LoadSubDword(inst, mem, address, 1);
        if (IsUint(num) || IsSint(num)) {
            raw[0] = int_bits(IsSint(num) ? signed_field(word, 0) : field(word, 0, false));
        } else {
            raw[0] = extract_f32(IsSnorm(num) ? unpack4x8_snorm(word) : unpack4x8(word), 0);
        }
        break;
    }
    case Gcn::DataFormat::Format8_8: {
        const Sirit::Id word = LoadSubDword(inst, mem, address, 2);
        if (IsUint(num) || IsSint(num)) {
            raw[0] = int_bits(IsSint(num) ? signed_field(word, 0) : field(word, 0, false));
            raw[1] = int_bits(IsSint(num) ? signed_field(word, 1) : field(word, 1, false));
        } else {
            const Sirit::Id vec = IsSnorm(num) ? unpack4x8_snorm(word) : unpack4x8(word);
            raw[0] = extract_f32(vec, 0);
            raw[1] = extract_f32(vec, 1);
        }
        break;
    }
    case Gcn::DataFormat::Format8_8_8_8: {
        const Sirit::Id word = LoadSubDword(inst, mem, address, 4);
        if (IsUint(num) || IsSint(num)) {
            for (u32 i = 0; i < 4; ++i) {
                raw[i] = int_bits(IsSint(num) ? signed_field(word, i) : field(word, i, false));
            }
        } else {
            const Sirit::Id vec = IsSnorm(num) ? unpack4x8_snorm(word) : unpack4x8(word);
            for (u32 i = 0; i < 4; ++i) {
                raw[i] = extract_f32(vec, i);
            }
        }
        break;
    }
    case Gcn::DataFormat::Format16: {
        const Sirit::Id word = LoadSubDword(inst, mem, address, 2);
        if (IsUint(num) || IsSint(num)) {
            raw[0] = int_bits(IsSint(num) ? signed_field(word, 0) : field(word, 0, false));
        } else {
            const Sirit::Id vec = IsFloat16(num) ? unpack2x16_half(word)
                                                 : (IsSnorm(num) ? unpack2x16_snorm(word)
                                                                 : unpack2x16(word));
            raw[0] = extract_f32(vec, 0);
        }
        break;
    }
    case Gcn::DataFormat::Format16_16: {
        const Sirit::Id word = LoadSubDword(inst, mem, address, 4);
        if (IsUint(num) || IsSint(num)) {
            raw[0] = int_bits(IsSint(num) ? signed_field(word, 0) : field(word, 0, false));
            raw[1] = int_bits(IsSint(num) ? signed_field(word, 1) : field(word, 1, false));
        } else {
            const Sirit::Id vec = IsFloat16(num) ? unpack2x16_half(word)
                                                 : (IsSnorm(num) ? unpack2x16_snorm(word)
                                                                 : unpack2x16(word));
            raw[0] = extract_f32(vec, 0);
            raw[1] = extract_f32(vec, 1);
        }
        break;
    }
    case Gcn::DataFormat::Format16_16_16_16: {
        const Sirit::Id low = LoadWord(inst, mem, word_at(0));
        const Sirit::Id high = LoadWord(inst, mem, word_at(1));
        for (u32 half = 0; half < 2; ++half) {
            const Sirit::Id word = half == 0 ? low : high;
            if (IsUint(num) || IsSint(num)) {
                for (u32 i = 0; i < 2; ++i) {
                    raw[half * 2 + i] =
                        int_bits(IsSint(num) ? signed_field(word, i) : field(word, i, false));
                }
            } else {
                const Sirit::Id vec = IsFloat16(num)
                                          ? unpack2x16_half(word)
                                          : (IsSnorm(num) ? unpack2x16_snorm(word)
                                                          : unpack2x16(word));
                raw[half * 2] = extract_f32(vec, 0);
                raw[half * 2 + 1] = extract_f32(vec, 1);
            }
        }
        break;
    }
    case Gcn::DataFormat::Format10_11_11: {
        const Sirit::Id word = LoadWord(inst, mem, word_at(0));
        raw[0] = UfloatToF32(6, field(word, 0, false));
        raw[1] = UfloatToF32(6, field(word, 1, false));
        raw[2] = UfloatToF32(5, field(word, 2, false));
        break;
    }
    case Gcn::DataFormat::Format2_10_10_10: {
        const Sirit::Id word = LoadWord(inst, mem, word_at(0));
        static constexpr std::array<f32, 4> kUnormScale{1023.0f, 1023.0f, 1023.0f, 3.0f};
        static constexpr std::array<f32, 4> kSnormScale{511.0f, 511.0f, 511.0f, 1.0f};
        for (u32 i = 0; i < 4; ++i) {
            if (IsUint(num) || IsSint(num)) {
                raw[i] = int_bits(IsSint(num) ? signed_field(word, i) : field(word, i, false));
            } else if (IsUnorm(num)) {
                const Sirit::Id as_float =
                    module_.OpConvertUToF(T(Basic::F32), field(word, i, false));
                raw[i] = NoteType(
                    module_.OpFDiv(T(Basic::F32), as_float, ConstF32(kUnormScale[i])),
                    T(Basic::F32));
            } else {
                const Sirit::Id as_float =
                    module_.OpConvertSToF(T(Basic::F32), signed_field(word, i));
                raw[i] = NoteType(
                    module_.OpFDiv(T(Basic::F32), as_float, ConstF32(kSnormScale[i])),
                    T(Basic::F32));
            }
        }
        break;
    }
    case Gcn::DataFormat::Format32:
    case Gcn::DataFormat::Format32_32:
    case Gcn::DataFormat::Format32_32_32:
    case Gcn::DataFormat::Format32_32_32_32: {
        for (u32 i = 0; i < layout.components; ++i) {
            raw[i] = AsF32(LoadWord(inst, mem, word_at(i)));
        }
        break;
    }
    default:
        return Fail("buffer_form", "unsupported data format");
    }

    // The old path pads missing components with zero and applies the conversion to the format's
    // own components only, then the destination select.
    std::array<Sirit::Id, 4> converted{ConstU32(0), ConstU32(0), ConstU32(0), ConstU32(0)};
    for (u32 i = 0; i < layout.components; ++i) {
        converted[i] = ReadComponentConversion(raw[i], format.num_conversion);
    }
    std::array<Sirit::Id, 4> out{};
    for (u32 i = 0; i < 4; ++i) {
        const u32 select = u32(format.swizzle.array[i]);
        if (select >= u32(Gcn::CompSwizzle::Red)) {
            out[i] = converted[select - u32(Gcn::CompSwizzle::Red)];
        } else if (select == u32(Gcn::CompSwizzle::One)) {
            out[i] = ConstF32(1.0f);
        } else {
            out[i] = ConstU32(0);
        }
    }
    const std::vector<u32> results = MemResults(inst.imm);
    for (u32 word = 0; word < mem.words && word < 4; ++word) {
        if (word < results.size() && results[word] != Ir::NoValue) {
            // The IR result words are raw dwords; the lowered component may be a float, so
            // its bit pattern is what lands in the VGPR.
            SetValue(results[word], AsU32(out[word]), T(Basic::U32));
        }
    }
    return true;
}

bool Builder::EmitFormattedBufferStore(const Ir::Inst& inst, const Ir::MemInfo& mem,
                                       const Plan::BufferFormat& format) {
    if (format.data_format == Gcn::DataFormat::FormatInvalid) {
        // A store through the zero format writes nothing (the old frontend invalidated it).
        return true;
    }
    const Layout layout = LayoutOf(format.data_format);
    if (layout.components == 0) {
        return Fail("buffer_form", "unsupported data format");
    }
    const Sirit::Id address = BufferAddress(inst, mem);
    const auto word_at = [&](u32 word) {
        return word == 0 ? address : AddU32(address, ConstU32(word * 4));
    };

    // The instruction's data words, padded with zero as the old path's vec4 is.
    std::array<Sirit::Id, 4> data{ConstF32(0.0f), ConstF32(0.0f), ConstF32(0.0f),
                                  ConstF32(0.0f)};
    const auto args = program_.Args(inst);
    for (u32 i = 0; i < 4 && i < mem.data_words; ++i) {
        data[i] = AsF32(Value(args[mem.data_arg + i]));
    }
    // Undo the destination select, then convert and pack the format's own components.
    const Gcn::CompMapping inverse = format.swizzle.Inverse();
    std::array<Sirit::Id, 4> components{ConstF32(0.0f), ConstF32(0.0f), ConstF32(0.0f),
                                        ConstF32(0.0f)};
    for (u32 i = 0; i < 4; ++i) {
        const u32 select = u32(inverse.array[i]);
        if (select >= u32(Gcn::CompSwizzle::Red)) {
            components[i] = data[select - u32(Gcn::CompSwizzle::Red)];
        } else if (select == u32(Gcn::CompSwizzle::One)) {
            components[i] = ConstF32(1.0f);
        } else {
            components[i] = ConstF32(0.0f);
        }
    }
    for (u32 i = 0; i < layout.components; ++i) {
        components[i] = WriteComponentConversion(components[i], format.num_conversion);
    }

    const auto insert_field = [&](Sirit::Id word, u32 component) {
        return module_.OpBitFieldInsert(
            T(Basic::U32), word, AsU32(components[component]),
            ConstU32(FieldOffset(layout, component)), ConstU32(layout.width[component]));
    };
    const auto pack4x8 = [&]() -> Sirit::Id {
        if (IsUint(format.num_format) || IsSint(format.num_format)) {
            Sirit::Id word = AsU32(components[0]);
            for (u32 i = 1; i < 4; ++i) {
                word = insert_field(word, i);
            }
            return word;
        }
        const std::vector<Sirit::Id> values{components[0], components[1], components[2],
                                            components[3]};
        const Sirit::Id vector =
            module_.OpCompositeConstruct(Vec(T(Basic::F32), 4), values);
        return IsSnorm(format.num_format)
                   ? module_.OpPackSnorm4x8(T(Basic::U32), vector)
                   : module_.OpPackUnorm4x8(T(Basic::U32), vector);
    };
    const auto pack2x16 = [&](Sirit::Id low, Sirit::Id high) -> Sirit::Id {
        if (IsUint(format.num_format) || IsSint(format.num_format)) {
            return module_.OpBitFieldInsert(T(Basic::U32), AsU32(low), AsU32(high),
                                            ConstU32(16), ConstU32(16));
        }
        const std::vector<Sirit::Id> values{low, high};
        const Sirit::Id vector =
            module_.OpCompositeConstruct(Vec(T(Basic::F32), 2), values);
        if (IsFloat16(format.num_format)) {
            return module_.OpPackHalf2x16(T(Basic::U32), vector);
        }
        return IsSnorm(format.num_format) ? module_.OpPackSnorm2x16(T(Basic::U32), vector)
                                          : module_.OpPackUnorm2x16(T(Basic::U32), vector);
    };

    switch (format.data_format) {
    case Gcn::DataFormat::Format8:
        return StoreSubDword(inst, mem, address, 1, pack4x8());
    case Gcn::DataFormat::Format8_8:
        return StoreSubDword(inst, mem, address, 2, pack4x8());
    case Gcn::DataFormat::Format8_8_8_8:
        return StoreBufferDword(inst, mem, address, pack4x8());
    case Gcn::DataFormat::Format16:
        return StoreSubDword(inst, mem, address, 2, pack2x16(components[0], components[1]));
    case Gcn::DataFormat::Format16_16:
        return StoreBufferDword(inst, mem, address, pack2x16(components[0], components[1]));
    case Gcn::DataFormat::Format16_16_16_16:
        return StoreBufferDword(inst, mem, word_at(0), pack2x16(components[0], components[1])) &&
               StoreBufferDword(inst, mem, word_at(1), pack2x16(components[2], components[3]));
    case Gcn::DataFormat::Format10_11_11: {
        Sirit::Id word = F32ToUfloat(6, components[0]);
        word = module_.OpBitFieldInsert(T(Basic::U32), word,
                                        F32ToUfloat(6, components[1]), ConstU32(11),
                                        ConstU32(11));
        word = module_.OpBitFieldInsert(T(Basic::U32), word,
                                        F32ToUfloat(5, components[2]), ConstU32(22),
                                        ConstU32(10));
        return StoreBufferDword(inst, mem, address, word);
    }
    case Gcn::DataFormat::Format2_10_10_10: {
        static constexpr std::array<f32, 4> kUnormScale{1023.0f, 1023.0f, 1023.0f, 3.0f};
        static constexpr std::array<f32, 4> kSnormScale{511.0f, 511.0f, 511.0f, 1.0f};
        Sirit::Id word = ConstU32(0);
        for (u32 i = 0; i < 4; ++i) {
            Sirit::Id packed{};
            if (IsUint(format.num_format) || IsSint(format.num_format)) {
                packed = AsU32(components[i]);
            } else if (IsUnorm(format.num_format)) {
                const Sirit::Id clamped = module_.OpFClamp(T(Basic::F32), components[i],
                                                           ConstF32(0.0f), ConstF32(1.0f));
                const Sirit::Id scaled =
                    module_.OpFMul(T(Basic::F32), clamped, ConstF32(kUnormScale[i]));
                packed = module_.OpConvertFToU(T(Basic::U32),
                                               module_.OpRoundEven(T(Basic::F32), scaled));
            } else {
                const Sirit::Id clamped = module_.OpFClamp(T(Basic::F32), components[i],
                                                           ConstF32(-1.0f), ConstF32(1.0f));
                const Sirit::Id scaled =
                    module_.OpFMul(T(Basic::F32), clamped, ConstF32(kSnormScale[i]));
                packed = module_.OpConvertFToS(T(Basic::U32),
                                               module_.OpRoundEven(T(Basic::F32), scaled));
            }
            word = module_.OpBitFieldInsert(T(Basic::U32), word, packed,
                                            ConstU32(FieldOffset(layout, i)),
                                            ConstU32(layout.width[i]));
        }
        return StoreBufferDword(inst, mem, address, word);
    }
    case Gcn::DataFormat::Format32:
    case Gcn::DataFormat::Format32_32:
    case Gcn::DataFormat::Format32_32_32:
    case Gcn::DataFormat::Format32_32_32_32:
        for (u32 i = 0; i < layout.components; ++i) {
            if (!StoreBufferDword(inst, mem, word_at(i), AsU32(components[i]))) {
                return false;
            }
        }
        return true;
    default:
        return Fail("buffer_form", "unsupported data format");
    }
    return true;
}

} // namespace GcnV2::Spirv
