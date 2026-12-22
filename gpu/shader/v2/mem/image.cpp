// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: MIMG. The T# is four scalar registers (eight with R128), the
// S# four more; DMASK selects the returned or stored components and the mnemonic carries the
// LOD/bias/derivative/offset/compare modifiers. Stores and atomics take their data from the
// VDATA register group and image atomics return the previous value there.
#include <bit>
#include <string_view>

#include "shader/v2/decode/mimg_modifiers.h"
#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitImageMemory(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    const auto& mimg = inst.control.mimg;

    MemInfo info;
    info.space = MemSpace::Image;
    info.dmask = u8(mimg.dmask);
    info.image_mods = u32(mimg.mod);
    if (name.starts_with("IMAGE_GATHER")) {
        info.kind = MemKind::ImageGather;
        info.access = MemRead;
    } else if (name.starts_with("IMAGE_SAMPLE")) {
        info.kind = MemKind::ImageSample;
        info.access = MemRead;
    } else if (name.starts_with("IMAGE_LOAD")) {
        info.kind = MemKind::ImageLoad;
        info.access = MemRead;
    } else if (name.starts_with("IMAGE_STORE")) {
        info.kind = MemKind::ImageStore;
        info.access = MemWrite;
    } else if (name.starts_with("IMAGE_ATOMIC")) {
        info.kind = MemKind::ImageAtomic;
        info.access = u8(MemAtomic | MemRead | MemWrite);
    } else {
        info.kind = MemKind::ImageQuery;
        info.access = MemRead;
    }
    if (mimg.glc) {
        info.flags |= MemGlc;
    }
    if (mimg.slc) {
        info.flags |= MemSlc;
    }
    if (mimg.tfe) {
        info.flags |= MemTfe;
    }
    if (mimg.lwe) {
        info.flags |= MemLwe;
    }
    if (mimg.unrm) {
        info.flags |= MemUnrm;
    }
    if (mimg.r128) {
        info.flags |= MemR128;
    }
    if (mimg.da) {
        info.flags |= MemDa;
    }
    if ((u32(mimg.mod) & (1u << u32(GcnV2::MimgModifier::Pcf))) != 0) {
        info.flags |= MemCompare;
    }

    const u32 result_words = MemoryWordCount(inst);
    info.words = u8(info.kind == MemKind::ImageStore ? 0 : result_words);
    std::vector<u32> args;
    info.address_arg = 0;
    // Coordinates, LOD/bias/offset/compare and six derivative registers, as the old frontend
    // reads them; IMAGE_GET_RESINFO takes one LOD dword only.
    u32 address_words = 4;
    if (info.kind == MemKind::ImageSample || info.kind == MemKind::ImageGather) {
        const u32 mods = u32(mimg.mod);
        address_words += ((mods & (1u << u32(GcnV2::MimgModifier::Offset))) != 0 ? 1u : 0u) +
                         ((mods & (1u << u32(GcnV2::MimgModifier::LodBias))) != 0 ? 1u : 0u) +
                         ((mods & (1u << u32(GcnV2::MimgModifier::Pcf))) != 0 ? 1u : 0u) +
                         ((mods & (1u << u32(GcnV2::MimgModifier::Derivative))) != 0 ? 6u : 0u) +
                         ((mods & (1u << u32(GcnV2::MimgModifier::CoarseDerivative))) != 0 ? 6u : 0u) +
                         // The clamp word follows the coordinates (ImageModifierWords excludes
                         // it from the prefix). The module consumes it without a MinLod operand.
                         ((mods & (1u << u32(GcnV2::MimgModifier::LodClamp))) != 0 ? 1u : 0u);
    } else if (info.kind == MemKind::ImageQuery &&
               name.starts_with("IMAGE_GET_RESINFO")) {
        address_words = 1;
    }
    info.address_words = u8(address_words);
    for (u32 i = 0; i < address_words; ++i) {
        args.push_back(ReadVgprDword(*this, inst.src[0].code + i));
    }
    info.resource_arg = u8(args.size());
    // A 256-bit T# (eight dwords) is the normal form; R128 selects a four-dword resource.
    info.resource_dwords = u8(mimg.r128 ? 4 : 8);
    AppendSgprDwords(*this, args, inst.src[2].code * 4, info.resource_dwords);

    const bool sampled = info.kind == MemKind::ImageSample || info.kind == MemKind::ImageGather;
    const bool query_lod =
        info.kind == MemKind::ImageQuery && name.starts_with("IMAGE_GET_LOD");
    if ((sampled || query_lod) && inst.src[3].field != GcnV2::OperandField::Undefined) {
        info.sampler_arg = u8(args.size());
        info.sampler_dwords = 4;
        AppendSgprDwords(*this, args, inst.src[3].code * 4, 4);
    }

    const u32 vdata = inst.dst[0].code;
    if ((info.kind == MemKind::ImageStore || info.kind == MemKind::ImageAtomic) &&
        block != nullptr && block->divergent) {
        // Lane regions may lower to selects (paired compute waves, for example). Memory
        // side effects still need their own EXEC operand, just like buffer stores/atomics.
        info.exec_arg = u8(args.size());
        args.push_back(Exec());
    }
    if (info.kind == MemKind::ImageStore) {
        info.data_words = u8(std::popcount(mimg.dmask));
        info.words = 0;
        info.data_arg = u8(args.size());
        for (u32 i = 0; i < info.data_words; ++i) {
            args.push_back(ReadVgprDword(*this, vdata + i));
        }
        AddMemoryVoid(inst, info, args);
        return;
    }
    if (info.kind == MemKind::ImageAtomic) {
        info.data_words = u8(name.find("CMPSWAP") != std::string_view::npos ? 2 : 1);
        info.data_arg = u8(args.size());
        for (u32 i = 0; i < info.data_words; ++i) {
            args.push_back(ReadVgprDword(*this, vdata + i));
        }
        // Like buffer atomics, image atomics return the previous value only with GLC.
        const u32 result = mimg.glc != 0 ? 1 : 0;
        info.words = u8(result);
        if (result == 0) {
            AddMemoryVoid(inst, info, args);
            return;
        }
        DefineMemoryWords(inst, inst.dst[0], info, args, 1);
        return;
    }
    DefineMemoryWords(inst, inst.dst[0], info, args, result_words);
}

} // namespace GcnV2::Ir
