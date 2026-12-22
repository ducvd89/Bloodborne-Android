// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, BB_LAYER_MEMORY: a compute program whose V# spans guest memory the layer
// keeps in discontiguous host pages. The descriptor holds the buffer cache's 32-byte PagedRecord
// (base, size, write, trash, guest-mirror table start); the module follows the session's BDA page
// table exactly as the old backend's PagedPointer does.
#include "shader/abi_v2/bindings.h"
#include "shader/profile.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::BdaPageTableVar() {
    if (bda_pagetable_var_.value != 0) {
        return bda_pagetable_var_;
    }
    const u32 binding = compute_ != nullptr && compute_->bda_pagetable_binding != 0
                            ? compute_->bda_pagetable_binding
                            : ::Shader::AbiV2::BdaPageTableBinding;
    // The table is an array of u64 entries, but the module declares it as the same dword array
    // the other storage buffers use and reads each entry as two words: a second runtime-array
    // type would only duplicate a type declaration (Sirit caches them).
    const Sirit::Id block = BufferStruct();
    const Sirit::Id pointer = Ptr(spv::StorageClass::StorageBuffer, block);
    const Sirit::Id var = module_.AddGlobalVariable(pointer, spv::StorageClass::StorageBuffer);
    module_.Name(var, "bda_page_table");
    module_.Decorate(var, spv::Decoration::DescriptorSet, 0u);
    module_.Decorate(var, spv::Decoration::Binding, binding);
    bda_pagetable_var_ = var;
    return var;
}

Sirit::Id Builder::PagedRecordWord(u32 slot, u32 word) {
    const Sirit::Id buffer = BufferVar(slot);
    if (buffer.value == 0) {
        return ConstU32(0u);
    }
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), buffer, ConstU32(0u),
        ConstU32(word));
    return NoteType(module_.OpLoad(T(Basic::U32), pointer), T(Basic::U32));
}

Sirit::Id Builder::PagedLoadWord(const Ir::Inst& inst, u32 slot, Sirit::Id byte_address) {
    (void)inst;
    const Sirit::Id u32_type = T(Basic::U32);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id bool_type = T(Basic::Bool);
    const u32 shift = compute_ != nullptr && compute_->sparse_page_shift != 0
                          ? compute_->sparse_page_shift
                          : 12u;
    const auto record_u64 = [&](u32 word) {
        return module_.OpBitwiseOr(
            u64_type, module_.OpUConvert(u64_type, PagedRecordWord(slot, word)),
            module_.OpShiftLeftLogical(
                u64_type, module_.OpUConvert(u64_type, PagedRecordWord(slot, word + 1u)),
                ConstU32(32u)));
    };
    const auto table_u64 = [&](Sirit::Id page) {
        const Sirit::Id index = module_.OpIMul(u32_type, page, ConstU32(2u));
        const Sirit::Id pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, u32_type), BdaPageTableVar(), ConstU32(0u),
            index);
        const Sirit::Id low = NoteType(module_.OpLoad(u32_type, pointer), u32_type);
        const Sirit::Id high_pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, u32_type), BdaPageTableVar(), ConstU32(0u),
            module_.OpIAdd(u32_type, index, ConstU32(1u)));
        const Sirit::Id high = NoteType(module_.OpLoad(u32_type, high_pointer), u32_type);
        return module_.OpBitwiseOr(u64_type, module_.OpUConvert(u64_type, low),
                                   module_.OpShiftLeftLogical(
                                       u64_type, module_.OpUConvert(u64_type, high),
                                       ConstU32(32u)));
    };
    const Sirit::Id base = record_u64(0u);
    const Sirit::Id size = module_.OpUConvert(u64_type, PagedRecordWord(slot, 2u));
    const Sirit::Id trash = record_u64(4u);
    // The GCN address is the in-buffer byte offset; the record's base makes it a guest address.
    const Sirit::Id offset = module_.OpUConvert(u64_type, AsU32(byte_address));
    const Sirit::Id address = module_.OpIAdd(u64_type, base, offset);
    // The table covers [PageTableBase, +PageTableSpan) only; entries are window-relative.
    const Sirit::Id window =
        module_.OpISub(u64_type, address, ConstU64(::Shader::PageTableBase));
    const Sirit::Id in_window =
        module_.OpULessThan(bool_type, window, ConstU64(::Shader::PageTableSpan));
    const Sirit::Id page = module_.OpUConvert(
        u32_type, module_.OpShiftRightLogical(u64_type, window, ConstU32(shift)));
    // A page outside the window is never dereferenced: index entry zero instead.
    const Sirit::Id safe_page = module_.OpSelect(u32_type, in_window, page, ConstU32(0u));
    const Sirit::Id entry = table_u64(safe_page);
    // Dword-sized access: the last dword needs offset + 4 <= size. A smaller range reads zero.
    const Sirit::Id in_range = module_.OpULessThanEqual(
        bool_type, module_.OpIAdd(u64_type, offset, ConstU64(4u)), size);
    Sirit::Id guard = module_.OpLogicalAnd(bool_type, in_range, in_window);
    guard = module_.OpLogicalAnd(bool_type, guard,
                                 module_.OpINotEqual(bool_type, entry, ConstU64(0u)));
    const Sirit::Id in_page = module_.OpBitwiseAnd(
        u64_type, address, ConstU64((u64{1} << shift) - 1u));
    const Sirit::Id target = module_.OpSelect(
        u64_type, guard, module_.OpIAdd(u64_type, entry, in_page), trash);
    const Sirit::Id pointer = module_.OpConvertUToPtr(
        Ptr(spv::StorageClass::PhysicalStorageBuffer, u32_type), target);
    // The select needs a concrete value on both paths: the unmapped path reads the record's
    // trash dword, which the binder points at a zeroed page.
    const Sirit::Id loaded = NoteType(
        module_.OpLoad(u32_type, pointer, spv::MemoryAccessMask::Aligned, 4u), u32_type);
    return module_.OpSelect(u32_type, guard, loaded, ConstU32(0u));
}

void Builder::PagedStoreWord(u32 slot, Sirit::Id byte_address, Sirit::Id value,
                             bool guest_write) {
    const Sirit::Id u32_type = T(Basic::U32);
    const Sirit::Id u64_type = T(Basic::U64);
    const Sirit::Id bool_type = T(Basic::Bool);
    const u32 shift = compute_ != nullptr && compute_->sparse_page_shift != 0
                          ? compute_->sparse_page_shift
                          : 12u;
    const auto record_u64 = [&](u32 word) {
        return module_.OpBitwiseOr(
            u64_type, module_.OpUConvert(u64_type, PagedRecordWord(slot, word)),
            module_.OpShiftLeftLogical(
                u64_type, module_.OpUConvert(u64_type, PagedRecordWord(slot, word + 1u)),
                ConstU32(32u)));
    };
    const Sirit::Id base = record_u64(0u);
    const Sirit::Id size = module_.OpUConvert(u64_type, PagedRecordWord(slot, 2u));
    const Sirit::Id write = PagedRecordWord(slot, 3u);
    const Sirit::Id trash = record_u64(4u);
    const Sirit::Id table_start = PagedRecordWord(slot, 6u);
    const Sirit::Id offset = module_.OpUConvert(u64_type, AsU32(byte_address));
    const Sirit::Id address = module_.OpIAdd(u64_type, base, offset);
    const Sirit::Id window =
        module_.OpISub(u64_type, address, ConstU64(::Shader::PageTableBase));
    const Sirit::Id in_window =
        module_.OpULessThan(bool_type, window, ConstU64(::Shader::PageTableSpan));
    const Sirit::Id page = module_.OpUConvert(
        u32_type, module_.OpShiftRightLogical(u64_type, window, ConstU32(shift)));
    const Sirit::Id in_range = module_.OpULessThanEqual(
        bool_type, module_.OpIAdd(u64_type, offset, ConstU64(4u)), size);
    const Sirit::Id in_page = module_.OpBitwiseAnd(
        u64_type, address, ConstU64((u64{1} << shift) - 1u));
    const Sirit::Id value_bits = AsU32(value);
    const auto store = [&](Sirit::Id index_extra, bool require_write) {
        const Sirit::Id index = module_.OpIAdd(
            u32_type, module_.OpIMul(u32_type, page, ConstU32(2u)), index_extra);
        const Sirit::Id safe_index =
            module_.OpSelect(u32_type, in_window, index, ConstU32(0u));
        const Sirit::Id low_pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, u32_type), BdaPageTableVar(), ConstU32(0u),
            safe_index);
        const Sirit::Id low = NoteType(module_.OpLoad(u32_type, low_pointer), u32_type);
        const Sirit::Id high_pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::StorageBuffer, u32_type), BdaPageTableVar(), ConstU32(0u),
            module_.OpIAdd(u32_type, safe_index, ConstU32(1u)));
        const Sirit::Id high = NoteType(module_.OpLoad(u32_type, high_pointer), u32_type);
        const Sirit::Id entry = module_.OpBitwiseOr(
            u64_type, module_.OpUConvert(u64_type, low),
            module_.OpShiftLeftLogical(u64_type, module_.OpUConvert(u64_type, high),
                                       ConstU32(32u)));
        Sirit::Id guard = module_.OpLogicalAnd(bool_type, in_range, in_window);
        guard = module_.OpLogicalAnd(bool_type, guard,
                                     module_.OpINotEqual(bool_type, entry, ConstU64(0u)));
        if (require_write) {
            // The guest-mirror half is only written when the binding is writable (the record's
            // write flag, set for a bind the layer lets write in place).
            guard = module_.OpLogicalAnd(
                bool_type, guard, module_.OpINotEqual(bool_type, write, ConstU32(0u)));
        }
        const Sirit::Id target = module_.OpSelect(
            u64_type, guard, module_.OpIAdd(u64_type, entry, in_page), trash);
        const Sirit::Id pointer = module_.OpConvertUToPtr(
            Ptr(spv::StorageClass::PhysicalStorageBuffer, u32_type), target);
        // Out-of-range and unmapped stores go to the record's trash page: the write is dropped
        // without a branch, and a private binding's write flag never opens the guest mirror.
        module_.OpStore(pointer, value_bits, spv::MemoryAccessMask::Aligned, 4u);
    };
    store(ConstU32(0u), false);
    if (guest_write) {
        // The buffer copy shader: the CPU reads what it wrote, so the store also lands in the
        // guest-view half of the table (the record's table_start names its first entry).
        store(module_.OpIMul(u32_type, table_start, ConstU32(2u)), true);
    }
}

} // namespace GcnV2::Spirv
