// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/decode/decode.h"

#include <cstring>

#include "shader/v2/decode/bytes.h"
#include "shader/v2/decode/common.h"
#include "shader/v2/decode/decode_encodings.h"
#include "shader/v2/decode/encoding.h"
#include "shader/v2/decode/extra.h"
#include "shader/v2/decode/format.h"

namespace GcnV2 {

namespace {

bool DecodeOne(std::span<const u8> code, size_t& offset, Inst& inst, DecodeError* error) {
    if (offset + 4 > code.size()) {
        return DecodeFail(error, offset, "truncated instruction");
    }
    const u32 token = ReadU32(code, offset);
    const Encoding encoding = EncodingOf(token);
    if (encoding == Encoding::Illegal) {
        return DecodeFail(error, offset, "illegal instruction encoding");
    }
    const u32 length = EncodingLength(encoding);
    if (offset + length > code.size()) {
        return DecodeFail(error, offset, "truncated instruction");
    }
    if (length == 4) {
        const u32 word = token;
        switch (encoding) {
        case Encoding::SOP2:
            DecodeSOP2(inst, word);
            break;
        case Encoding::SOPK:
            DecodeSOPK(inst, word);
            break;
        case Encoding::SOP1:
            DecodeSOP1(inst, word);
            break;
        case Encoding::SOPC:
            DecodeSOPC(inst, word);
            break;
        case Encoding::SOPP:
            DecodeSOPP(inst, word);
            break;
        case Encoding::SMRD:
            DecodeSMRD(inst, word);
            break;
        case Encoding::VOP2:
            DecodeVOP2(inst, word);
            break;
        case Encoding::VOP1:
            DecodeVOP1(inst, word);
            break;
        case Encoding::VOPC:
            DecodeVOPC(inst, word);
            break;
        case Encoding::VINTRP:
            DecodeVINTRP(inst, word);
            break;
        default:
            return DecodeFail(error, offset, "instruction encoding has no 32-bit decoder");
        }
    } else {
        const u64 word = ReadU64(code, offset);
        switch (encoding) {
        case Encoding::VOP3:
            DecodeVOP3(inst, word);
            break;
        case Encoding::VOP3P:
            DecodeVOP3P(inst, word);
            break;
        case Encoding::MUBUF:
            DecodeMUBUF(inst, word);
            break;
        case Encoding::MTBUF:
            DecodeMTBUF(inst, word);
            break;
        case Encoding::MIMG:
            DecodeMIMG(inst, word);
            break;
        case Encoding::DS:
            DecodeDS(inst, word);
            break;
        case Encoding::EXP:
            DecodeEXP(inst, word);
            break;
        default:
            return DecodeFail(error, offset, "instruction encoding has no 64-bit decoder");
        }
    }
    if (!ApplyFormat(inst, encoding)) {
        return DecodeFail(error, offset, "instruction not in the format table");
    }
    // Only 32-bit encodings carry literals and SDWA/DPP dwords.
    if (length == 4) {
        size_t extra = offset + 4;
        if (!ReadLiteral(inst, encoding, code, extra)) {
            return DecodeFail(error, offset, "truncated literal dword");
        }
        if (!ReadSdwa(inst, encoding, code, extra)) {
            return DecodeFail(error, offset, "truncated SDWA dword");
        }
        if (!ReadDpp(inst, code, extra)) {
            return DecodeFail(error, offset, "truncated or invalid DPP dword");
        }
    }
    FixOperandTypes(inst);
    if (offset + inst.length > code.size()) {
        return DecodeFail(error, offset, "instruction overruns the program");
    }
    return true;
}

} // namespace

bool DecodeProgram(std::span<const u8> code, std::vector<Inst>& out, DecodeError* error) {
    out.clear();
    size_t offset = 0;
    while (offset < code.size()) {
        Inst inst{};
        const size_t start = offset;
        if (!DecodeOne(code, offset, inst, error)) {
            return false;
        }
        offset = start + inst.length;
        out.push_back(inst);
    }
    return true;
}

} // namespace GcnV2
