// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: MUBUF/MTBUF. The V# is four scalar registers; the address
// comes from the offset VGPR (offen), the index VGPR (idxen) or a 64-bit VGPR pair (addr64),
// plus the 12-bit instruction offset and the scalar offset. Typed accesses carry dfmt/nfmt.
#include <string_view>

#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitBufferMemory(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    const bool mtbuf = inst.encoding == GcnV2::Encoding::MTBUF;
    const auto& common = inst.control.mubuf;
    const auto& mt = inst.control.mtbuf;

    MemInfo info;
    info.space = MemSpace::Global;
    const bool atomic = name.find("_ATOMIC") != std::string_view::npos;
    const bool store = name.find("_STORE") != std::string_view::npos;
    const bool load = name.find("_LOAD") != std::string_view::npos;
    if (!atomic && !store && !load) {
        // BUFFER_WBINVL1, BUFFER_WBINVL1_SC.
        info.kind = MemKind::CacheOp;
        info.space = MemSpace::None;
        AddMemoryVoid(inst, info, {});
        return;
    }
    const u32 count = mtbuf ? u32(mt.count) : u32(common.count);
    const u32 words = count == 0 ? 1 : count;
    const u32 offset = mtbuf ? u32(mt.offset) : u32(common.offset);
    const u32 glc = mtbuf ? u32(mt.glc) : u32(common.glc);
    const u32 slc = mtbuf ? u32(mt.slc) : u32(common.slc);
    const u32 tfe = mtbuf ? u32(mt.tfe) : u32(common.tfe);
    const u32 offen = mtbuf ? u32(mt.offen) : u32(common.offen);
    const u32 idxen = mtbuf ? u32(mt.idxen) : u32(common.idxen);
    const u32 addr64 = mtbuf ? u32(mt.addr64) : u32(common.addr64);
    const u32 lds = mtbuf ? 0 : u32(common.lds);

    const u32 result_words = atomic ? (glc ? words : 0) : (store || lds ? 0 : MemoryWordCount(inst));
    info.kind = atomic ? MemKind::BufferAtomic : (store ? MemKind::BufferStore : MemKind::BufferLoad);
    info.access = atomic ? u8(MemAtomic | MemRead | MemWrite) : (store ? MemWrite : u8(MemRead));
    info.words = u8(result_words);
    info.data_words = u8(atomic ? (name.find("CMPSWAP") != std::string_view::npos ? 2 * words : words)
                                : (store ? words : (lds ? 1 : 0)));
    info.size = mtbuf ? 0 : u8(common.size);
    if (name.find("SBYTE") != std::string_view::npos ||
        name.find("SSHORT") != std::string_view::npos) {
        info.flags |= MemSigned;
    }
    info.offset = offset;
    if (offen) {
        info.flags |= MemOffen;
    }
    if (idxen) {
        info.flags |= MemIdxen;
    }
    if (addr64) {
        info.flags |= MemAddr64;
    }
    if (lds) {
        info.flags |= MemLds;
    }
    if (glc) {
        info.flags |= MemGlc;
    }
    if (slc) {
        info.flags |= MemSlc;
    }
    if (tfe) {
        info.flags |= MemTfe;
    }
    if (name.find("_FORMAT_") != std::string_view::npos && !mtbuf) {
        // MTBUF (MemTyped) carries dfmt/nfmt in the instruction, so only a MUBUF formatted
        // access needs the draw's V# format. Setting this for MTBUF would make the plan demand
        // a V# that the lowering never reads.
        info.flags |= MemFormatted;
    }
    if (mtbuf) {
        info.flags |= MemTyped;
        info.dfmt = u16(mt.dfmt);
        info.nfmt = u16(mt.nfmt);
    }

    std::vector<u32> args;
    const u32 vaddr = inst.src[0].code;
    if (addr64) {
        GcnV2::InstOperand pair;
        pair.field = GcnV2::OperandField::VectorGPR;
        pair.code = vaddr;
        pair.type = GcnV2::ScalarType::Uint64;
        info.address_arg = 0;
        args.push_back(ReadOperand(pair, Type::B64));
    } else {
        // VADDR is the buffer index when idxen is set; the vector offset is the second VGPR
        // with idxen and the first without it (the old frontend's BufferAddress,
        // frontend/translate/vector_memory.cpp).
        if (idxen) {
            info.index_arg = u8(args.size());
            args.push_back(ReadVgprDword(*this, vaddr));
        }
        if (offen) {
            info.address_arg = u8(args.size());
            args.push_back(ReadVgprDword(*this, idxen ? vaddr + 1 : vaddr));
        }
    }
    info.soffset_arg = u8(args.size());
    if (inst.src[3].field == GcnV2::OperandField::Undefined || inst.src[3].code == 0x7F) {
        // 0x7F in the 8-bit SOFFSET field means "no scalar offset"; FieldOf maps it to
        // ExecHi, so it must be special-cased before ReadOperand.
        args.push_back(Const32(0));
    } else {
        args.push_back(ReadOperand(inst.src[3], Type::B32));
    }
    info.resource_arg = u8(args.size());
    info.resource_dwords = 4;
    AppendSgprDwords(*this, args, inst.src[2].code * 4, 4);

    const u32 vdata = inst.src[1].code;
    if (info.data_words != 0) {
        info.data_arg = u8(args.size());
        for (u32 i = 0; i < info.data_words; ++i) {
            args.push_back(ReadVgprDword(*this, vdata + i));
        }
    }

    if ((store || atomic) && block != nullptr && block->divergent) {
        // The store/atomic runs under the wave's EXEC mask: lanes outside it must not touch
        // memory and their payload is the old (possibly undefined) register value. The v2
        // register writeback is LaneSelect-masked, memory is not, so the mask is part of the
        // node and the SPIR-V emitter predicates the access on the lane's bit.
        info.exec_arg = u8(args.size());
        args.push_back(Exec());
    }
    if (store || lds) {
        AddMemoryVoid(inst, info, args);
        return;
    }
    if (result_words == 0) {
        AddMemoryVoid(inst, info, args);
        return;
    }
    DefineMemoryWords(inst, inst.src[1], info, args, result_words);
}

} // namespace GcnV2::Ir
