// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: SMRD. S_LOAD_DWORD* reads a constant table through a 64-bit
// pointer in user data; S_BUFFER_LOAD_DWORD* reads through a four-dword V# in scalar registers.
// The offset field is a dword index in this port (as in the old frontend); the offset value
// register, when used, holds a byte offset, so the trace converts it.
#include <string_view>

#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

void Emitter::EmitScalarMemory(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    MemInfo info;
    info.space = MemSpace::Constant;
    if (name == "S_DCACHE_INV") {
        info.kind = MemKind::CacheOp;
        info.space = MemSpace::None;
        AddMemoryVoid(inst, info, {});
        return;
    }
    if (name == "S_MEMTIME") {
        info.kind = MemKind::Clock;
        info.space = MemSpace::None;
        info.access = MemRead;
        info.words = 2;
        DefineMemoryWords(inst, inst.dst[0], info, {}, 2);
        return;
    }
    const bool buffer = name.starts_with("S_BUFFER_");
    const u32 words = MemoryWordCount(inst);
    info.kind = MemKind::ScalarLoad;
    info.access = MemRead;
    info.words = u8(words);
    info.size = 4;

    u32 offset_value = NoValue;
    if (inst.control.smrd.imm) {
        info.offset = inst.control.smrd.offset * 4;
        info.flags |= MemImmOffset;
    } else if (inst.control.smrd.offset == 0xFF) {
        // SQ_SRC_LITERAL: the dword offset follows the instruction.
        info.offset = inst.src[1].code * 4;
        info.flags |= MemImmOffset;
    } else {
        // The register holds a byte offset; `info.offset` stays 0.
        offset_value = ReadSgprDword(*this, inst.control.smrd.offset);
    }

    std::vector<u32> args;
    if (buffer) {
        // The V# occupies the four scalar registers at SBASE (the field is a pair index).
        info.resource_arg = 0;
        info.resource_dwords = 4;
        AppendSgprDwords(*this, args, inst.src[0].code * 2, 4);
    } else {
        info.address_arg = 0;
        info.address_words = 1;
        args.push_back(ReadSgprPair(*this, inst.src[0].code * 2));
    }
    if (offset_value != NoValue) {
        info.offset_arg = u8(args.size());
        args.push_back(offset_value);
    }
    DefineMemoryWords(inst, inst.dst[0], info, args, words);
}

} // namespace GcnV2::Ir
