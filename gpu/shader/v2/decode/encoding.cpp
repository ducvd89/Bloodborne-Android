// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/encoding.h"

namespace GcnV2 {

Encoding EncodingOf(u32 token) noexcept {
    // Longest fixed bit patterns first: 9, 7, 6, 5, 4, 2 and 1 bits.
    switch (Encoding(token & (0x1FFu << 23))) {
    case Encoding::SOP1:
    case Encoding::SOPP:
    case Encoding::SOPC:
        return Encoding(token & (0x1FFu << 23));
    default:
        break;
    }
    switch (Encoding(token & (0x7Fu << 25))) {
    case Encoding::VOP1:
    case Encoding::VOPC:
        return Encoding(token & (0x7Fu << 25));
    default:
        break;
    }
    switch (Encoding(token & (0x3Fu << 26))) {
    case Encoding::VOP3:
    case Encoding::VOP3P:
    case Encoding::EXP:
    case Encoding::VINTRP:
    case Encoding::DS:
    case Encoding::MUBUF:
    case Encoding::MTBUF:
    case Encoding::MIMG:
        return Encoding(token & (0x3Fu << 26));
    default:
        break;
    }
    if ((token & (0x1Fu << 27)) == u32(Encoding::SMRD)) {
        return Encoding::SMRD;
    }
    if ((token & (0xFu << 28)) == u32(Encoding::SOPK)) {
        return Encoding::SOPK;
    }
    if ((token & (0x3u << 30)) == u32(Encoding::SOP2)) {
        return Encoding::SOP2;
    }
    if ((token & (1u << 31)) == 0) {
        return Encoding::VOP2;
    }
    return Encoding::Illegal;
}

u32 EncodingLength(Encoding encoding) noexcept {
    switch (encoding) {
    case Encoding::VOP3:
    case Encoding::VOP3P:
    case Encoding::MUBUF:
    case Encoding::MTBUF:
    case Encoding::MIMG:
    case Encoding::DS:
    case Encoding::EXP:
        return 8;
    case Encoding::Illegal:
        return 0;
    default:
        return 4;
    }
}

} // namespace GcnV2
