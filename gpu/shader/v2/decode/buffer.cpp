// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"

namespace GcnV2 {

namespace {

/// Buffer operands: address, data, resource (4-register group), offset.
void SetBufferOperands(Inst& inst, u64 word) {
    Set(inst.src[0], OperandField::VectorGPR, Bits(word, 32, 39));
    Set(inst.src[1], OperandField::VectorGPR, Bits(word, 40, 47));
    Set(inst.src[2], OperandField::ScalarGPR, Bits(word, 48, 52));
    Set(inst.src[3], FieldOf(Bits(word, 56, 63)), Bits(word, 56, 63));
}

} // namespace

void DecodeMUBUF(Inst& inst, u64 word) {
    const u32 op = Bits(word, 18, 24);
    SetOpcode(inst, Encoding::MUBUF, op);
    SetBufferOperands(inst, word);
    auto& mubuf = inst.control.mubuf;
    mubuf = ControlOf<InstControlMUBUF>(word);
    const auto in = [op](u32 first, u32 last) { return op >= first && op <= last; };
    const auto set = [&mubuf](u32 count, u32 size) {
        mubuf.count = count;
        mubuf.size = size;
    };
    if (in(0, 3)) { // BUFFER_LOAD_FORMAT_X..XYZW
        const u32 count = op - 0 + 1;
        set(count, count * 4);
    } else if (in(4, 7)) { // BUFFER_STORE_FORMAT_X..XYZW
        const u32 count = op - 4 + 1;
        set(count, count * 4);
    } else if (in(12, 15)) { // BUFFER_LOAD_DWORD..DWORDX3
        const u32 count = op == 15 ? 3 : 1u << (op - 12);
        set(count, count * 4);
    } else if (in(28, 31)) { // BUFFER_STORE_DWORD..DWORDX3
        const u32 count = op == 31 ? 3 : 1u << (op - 28);
        set(count, count * 4);
    } else if (in(8, 11)) { // BUFFER_LOAD_UBYTE..SSHORT
        set(1, in(8, 9) ? 1 : 2);
    } else if (in(24, 26)) { // BUFFER_STORE_BYTE/SHORT
        set(1, op == 24 ? 1 : 2);
    } else if (in(48, 64)) { // BUFFER_ATOMIC_SWAP..FMAX
        set(1, 4);
    } else if (in(80, 96)) { // BUFFER_ATOMIC_SWAP_X2..FMAX_X2
        set(2, 8);
    }
}

void DecodeMTBUF(Inst& inst, u64 word) {
    const u32 op = Bits(word, 16, 18);
    SetOpcode(inst, Encoding::MTBUF, op);
    SetBufferOperands(inst, word);
    auto& mtbuf = inst.control.mtbuf;
    mtbuf = ControlOf<InstControlMTBUF>(word);
    if (op <= 3) { // TBUFFER_LOAD_FORMAT_X..XYZW
        mtbuf.count = op - 0 + 1;
    } else if (op >= 4 && op <= 7) { // TBUFFER_STORE_FORMAT_X..XYZW
        mtbuf.count = op - 4 + 1;
    }
}

} // namespace GcnV2
