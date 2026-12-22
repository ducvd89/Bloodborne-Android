// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: the payload of a typed memory, export or interpolation node.
// One machine instruction becomes one or more IR nodes (one per result dword, as the IR has a
// single result per node); every node carries the same MemInfo plus its `word` index. The
// argument order is canonical: address operands, then the resource descriptor dwords, then the
// sampler, then the stored data words. MemInfo names the first index of each group so the
// resource planner and the future SPIR-V emitter do not have to parse the machine encoding again.
#pragma once

#include <string_view>

#include "common/types.h"

#include "shader/v2/ir/op.h"

namespace GcnV2::Ir {

enum class MemKind : u8 {
    ScalarLoad, ///< S_LOAD_DWORD*, S_BUFFER_LOAD_DWORD*, S_MEMTIME
    BufferLoad,
    BufferStore,
    BufferAtomic,
    Swizzle, ///< DS_SWIZZLE_B32: a lane permutation, not a shared-memory access
    ImageSample,
    ImageGather,
    ImageLoad,
    ImageStore,
    ImageAtomic,
    ImageQuery, ///< IMAGE_GET_RESINFO / IMAGE_GET_LOD
    SharedLoad,
    SharedStore,
    SharedAtomic,
    DataAppend,
    DataConsume,
    Export,
    Interp,
    Clock,
    CacheOp,
};

enum class MemSpace : u8 {
    Constant,
    Global,
    Image,
    Shared,
    Gds,
    Export,
    Interp,
    None,
};

enum MemAccess : u8 {
    MemRead = 1u << 0,
    MemWrite = 1u << 1,
    MemAtomic = 1u << 2,
};

enum MemFlags : u32 {
    MemOffen = 1u << 0,
    MemIdxen = 1u << 1,
    MemAddr64 = 1u << 2,
    MemLds = 1u << 3,
    MemGlc = 1u << 4,
    MemSlc = 1u << 5,
    MemTfe = 1u << 6,
    MemLwe = 1u << 7,
    MemUnrm = 1u << 8,
    MemR128 = 1u << 9,
    MemImmOffset = 1u << 10,
    MemDual = 1u << 11,
    MemGds = 1u << 12,
    MemStride = 1u << 13,
    MemSrc2 = 1u << 14,
    MemSigned = 1u << 15,
    MemTyped = 1u << 16,     ///< MTBUF carries dfmt/nfmt in the instruction
    MemFormatted = 1u << 17, ///< BUFFER_*_FORMAT_*: typed by the V# format
    MemCompare = 1u << 18,   ///< image sample/gather with a compare value (PCF)
    MemCompr = 1u << 19,     ///< EXP of two packed 16-bit pairs
    MemDone = 1u << 20,
    MemVm = 1u << 21,
    MemDa = 1u << 22, ///< MIMG DA: the coordinates address an array slice
};

/// An absent group index in MemInfo.
inline constexpr u8 NoArg = 0xFF;

/// Where the machine instruction keeps each operand group in `Inst::args`.
struct MemInfo {
    MemKind kind = MemKind::ScalarLoad;
    MemSpace space = MemSpace::Constant;
    u8 access = 0;    ///< MemAccess bits
    u8 word = 0;      ///< which result dword this node carries
    u8 words = 1;     ///< result words of the machine instruction
    u32 group = 0;    ///< payload index of the first result word of the same instruction
    u8 data_words = 0; ///< stored/atomic data words at `data_arg`
    u8 size = 0;       ///< element size in bytes (1/2/4/8), 0 when not meaningful
    u8 address_arg = NoArg;
    u8 address_words = 0; ///< consecutive address VGPRs starting at `address_arg`
    u8 exec_arg = NoArg;  ///< wave EXEC mask (u64); read only in a divergent block
    u8 index_arg = NoArg; ///< the index VGPR of a buffer address (VADDR when idxen is set)
    u8 offset_arg = NoArg; ///< runtime SMRD offset in bytes (absent when immediate)
    u8 soffset_arg = NoArg; ///< MUBUF scalar offset (bytes)
    u8 resource_arg = NoArg;
    u8 resource_dwords = 0;
    u8 sampler_arg = NoArg;
    u8 sampler_dwords = 0;
    u8 data_arg = NoArg;
    u8 ds_offset0 = 0; ///< DS offset of the first address (dual forms)
    u8 ds_offset1 = 0; ///< DS offset of the second address (dual forms)
    u16 ds_offset = 0; ///< {offset1, offset0} for the non-dual forms
    u8 interp_mode = 0; ///< 0 P1, 1 P2, 2 MOV
    u8 interp_source = 0; ///< VGPR of the P1/P2 barycentric operand (the qualifier's source)
    u8 attr = 0;        ///< VINTRP attribute, EXP target
    u8 chan = 0;        ///< VINTRP channel
    u8 exp_en = 0;
    u8 exp_target = 0;
    u16 dfmt = 0;
    u16 nfmt = 0;
    u32 flags = 0;       ///< MemFlags
    u32 offset = 0;      ///< static byte offset (buffer) or dword offset (scalar)
    u32 image_mods = 0;  ///< GcnV2::MimgModifier bit set
    u8 dmask = 0;
    u16 name = 0; ///< index into Program::mem_names
};

/// DS element size in bytes. The decoder leaves `size` at zero for the PS4 B96/B128 forms, so
/// the mnemonic is the remaining source of truth.
[[nodiscard]] constexpr u32 DsElementBytes(std::string_view name, u8 size) noexcept {
    if (size != 0) {
        return size;
    }
    if (name.find("B128") != std::string_view::npos) {
        return 16;
    }
    if (name.find("B96") != std::string_view::npos) {
        return 12;
    }
    if (name.find("B64") != std::string_view::npos) {
        return 8;
    }
    if (name.find("B32") != std::string_view::npos) {
        return 4;
    }
    if (name.find("B16") != std::string_view::npos) {
        return 2;
    }
    if (name.find("B8") != std::string_view::npos) {
        return 1;
    }
    return 0;
}

/// How many 32-bit words `bytes` occupies (at least one).
[[nodiscard]] constexpr u32 WordsOfBytes(u32 bytes) noexcept {
    return bytes < 4 ? 1 : bytes / 4;
}

/// The IR opcode a memory kind lowers to.
[[nodiscard]] constexpr Op MemOpcode(MemKind kind) noexcept {
    switch (kind) {
    case MemKind::ScalarLoad:
    case MemKind::Clock:
        return Op::ScalarLoad;
    case MemKind::BufferLoad:
        return Op::BufferLoad;
    case MemKind::BufferStore:
        return Op::BufferStore;
    case MemKind::BufferAtomic:
        return Op::BufferAtomic;
    case MemKind::Swizzle:
        return Op::SharedLoad;
    case MemKind::ImageSample:
        return Op::ImageSample;
    case MemKind::ImageGather:
        return Op::ImageGather;
    case MemKind::ImageLoad:
        return Op::ImageLoad;
    case MemKind::ImageStore:
        return Op::ImageStore;
    case MemKind::ImageAtomic:
        return Op::ImageAtomic;
    case MemKind::ImageQuery:
        return Op::ImageQuery;
    case MemKind::SharedLoad:
        return Op::SharedLoad;
    case MemKind::SharedStore:
        return Op::SharedStore;
    case MemKind::SharedAtomic:
        return Op::SharedAtomic;
    case MemKind::DataAppend:
        return Op::DataAppend;
    case MemKind::DataConsume:
        return Op::DataConsume;
    case MemKind::Export:
        return Op::Export;
    case MemKind::Interp:
        return Op::Interp;
    case MemKind::CacheOp:
        return Op::CacheOp; // no data, but still explicit in the IR stream
    }
    return Op::Opaque;
}

/// Whether the opcode is a typed memory/export/interpolation node (not an ALU fallback).
[[nodiscard]] constexpr bool IsMemoryOp(Op op) noexcept {
    switch (op) {
    case Op::ScalarLoad:
    case Op::BufferLoad:
    case Op::BufferStore:
    case Op::BufferAtomic:
    case Op::ImageSample:
    case Op::ImageGather:
    case Op::ImageLoad:
    case Op::ImageStore:
    case Op::ImageAtomic:
    case Op::ImageQuery:
    case Op::SharedLoad:
    case Op::SharedStore:
    case Op::SharedAtomic:
    case Op::DataAppend:
    case Op::DataConsume:
    case Op::Export:
    case Op::Interp:
    case Op::CacheOp:
        return true;
    default:
        return false;
    }
}

} // namespace GcnV2::Ir
