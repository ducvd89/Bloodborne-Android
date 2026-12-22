// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: DS. LDS and GDS reads, writes, atomics, the append/consume
// ring and swizzles. The address is one VGPR plus an immediate offset; the dual forms have two
// 8-bit offsets, the other forms a 16-bit {offset1, offset0}. Element size comes from the
// decoded format (1/2/4/8 bytes, doubled for the 64-bit forms).
#include <string_view>

#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitSharedMemory(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    const auto& ds = inst.control.ds;

    // Checked against the AMD GCN ISA: the SRC2 forms take their second data operand from the
    // scalar SRC2 field (an SGPR), not from the VGPR field the decoder names src[2]; GWS forms
    // address the GDS ring through M0 and have their own ordering semantics. Neither is
    // implemented, and a wrong lower is worse than none, so they are counted as unsupported and
    // fail ir-check instead of silently becoming a shared-memory access with a false address.
    if (name.starts_with("DS_GWS_")) {
        NoteUnsupported(inst, "GWS not supported");
        ++program.memory_unsupported;
        return;
    }
    if (ds.relative) {
        NoteUnsupported(inst, "SRC2 form not supported");
        ++program.memory_unsupported;
        return;
    }

    MemInfo info;
    info.space = ds.gds ? MemSpace::Gds : MemSpace::Shared;
    info.ds_offset0 = u8(ds.offset0);
    info.ds_offset1 = u8(ds.offset1);
    info.ds_offset = u16((u32(ds.offset1) << 8) | u32(ds.offset0));
    if (ds.dual) {
        info.flags |= MemDual;
    }
    if (ds.gds) {
        info.flags |= MemGds;
    }
    if (ds.stride) {
        info.flags |= MemStride;
    }
    if (ds.sign) {
        info.flags |= MemSigned;
    }

    const bool append = name == "DS_APPEND";
    const bool consume = name == "DS_CONSUME" || name == "DS_ORDERED_COUNT";
    const bool swizzle = name.starts_with("DS_SWIZZLE");
    const bool write = name.find("_WRITE") != std::string_view::npos;
    const bool read = name.find("_READ") != std::string_view::npos || swizzle;
    const bool cmpst = name.find("CMPST") != std::string_view::npos;
    const bool mskor = name.find("MSKOR") != std::string_view::npos;
    const bool implicit_data = name.find("_INC_") != std::string_view::npos ||
                               name.find("_DEC_") != std::string_view::npos;
    const bool rtn = name.find("_RTN_") != std::string_view::npos;
    if (swizzle) {
        info.kind = MemKind::Swizzle;
        info.space = MemSpace::None;
        info.access = MemRead;
    } else if (consume) {
        // Both forms are atomic read-modify-writes of a GDS dword; consume only differs in
        // the operation (subtract) and in what the game does with the returned counter.
        info.kind = MemKind::DataConsume;
        info.access = u8(MemAtomic | MemRead | MemWrite);
    } else if (append) {
        info.kind = MemKind::DataAppend;
        info.access = u8(MemAtomic | MemRead | MemWrite);
    } else if (write) {
        info.kind = MemKind::SharedStore;
        info.access = MemWrite;
    } else if (read) {
        info.kind = MemKind::SharedLoad;
        info.access = MemRead;
    } else {
        info.kind = MemKind::SharedAtomic;
        info.access = u8(MemAtomic | MemRead | MemWrite);
    }

    const u32 element_bytes = DsElementBytes(name, u8(ds.size));
    const u32 element_words = WordsOfBytes(element_bytes);
    const u32 lanes = ds.dual ? 2 : 1;
    info.size = u8(element_bytes);
    const bool has_data = write || (!read && !append && !consume && !swizzle);
    u32 data_words = 0;
    if (has_data && !implicit_data) {
        data_words = (cmpst || mskor) ? 2 * element_words : element_words * lanes;
    } else if (swizzle) {
        data_words = 1;
    }
    const u32 result_words =
        (read && !swizzle) ? element_words * lanes
                           : (rtn ? element_words * lanes
                                  : (consume || append || swizzle ? 1 : 0));
    info.words = u8(result_words);
    info.data_words = u8(data_words);

    std::vector<u32> args;
    if (append || consume) {
        // Append/consume use the GDS ring address from M0[31:16] plus the DS offset, not VADDR.
        // They are always GDS accesses, whatever the encoding's GDS bit says.
        info.space = MemSpace::Gds;
        info.flags |= MemGds;
        GcnV2::InstOperand m0;
        m0.field = GcnV2::OperandField::M0;
        m0.type = GcnV2::ScalarType::Uint32;
        info.address_arg = 0;
        info.address_words = 1;
        args.push_back(ReadOperand(m0, Type::B32));
        // The hardware increments the counter by the number of active lanes and returns the
        // same old value to all of them; the shader adds the lane's MBCNT. The emitter needs
        // EXEC to reproduce the count and to elect one lane for the atomic.
        info.exec_arg = u8(args.size());
        args.push_back(Exec());
    } else if (!swizzle) {
        info.address_arg = 0;
        info.address_words = 1;
        args.push_back(ReadVgprDword(*this, inst.src[0].code));
    }
    if (data_words != 0) {
        info.data_arg = u8(args.size());
        const u32 first = data_words < element_words ? data_words : element_words;
        // DS_SWIZZLE_B32 permutes the single value in VADDR (src[0]); its DATA0 field is not
        // read by the hardware. Every other DS form takes its data from src[1].
        const u32 data_code = swizzle ? inst.src[0].code : inst.src[1].code;
        for (u32 i = 0; i < first; ++i) {
            args.push_back(ReadVgprDword(*this, data_code + i));
        }
        for (u32 i = first; i < data_words; ++i) {
            args.push_back(ReadVgprDword(*this, inst.src[2].code + (i - first)));
        }
    }

    if ((info.kind == MemKind::SharedAtomic || info.kind == MemKind::SharedStore) &&
        block != nullptr && block->divergent) {
        // Split compute flattens lane regions into selects. Inactive lanes must not write
        // LDS with their preserved register values, including addresses from an earlier stage.
        info.exec_arg = u8(args.size());
        args.push_back(Exec());
    }

    if (info.kind == MemKind::SharedStore) {
        AddMemoryVoid(inst, info, args);
        return;
    }
    if (result_words == 0) {
        AddMemoryVoid(inst, info, args);
        return;
    }
    DefineMemoryWords(inst, inst.dst[0], info, args, result_words);
}

} // namespace GcnV2::Ir
