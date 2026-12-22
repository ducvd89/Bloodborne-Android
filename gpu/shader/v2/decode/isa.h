// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the GCN3 instruction types the table-driven decoder produces. The
// opcode numbers and formats come from gpu/gcn/isa_table.inc (generated from Mesa ACO, MIT);
// no part of this module includes the old shadPS4 frontend.
#pragma once

#include <array>
#include <optional>

#include "common/types.h"
#include "gcn/isa_defs.h"

namespace GcnV2 {

/// An encoding by the fixed bits of its first dword (VOP2 has bit 31 clear).
enum class Encoding : u32 {
    BB_GCN_ENCODINGS(BB_X_VALUE)
    Illegal,
};

enum class InstClass : u32 {
    BB_GCN_INST_CLASSES(BB_X_NAME)
};

enum class InstCategory : u32 {
    BB_GCN_INST_CATEGORIES(BB_X_NAME)
};

enum class ScalarType : u32 {
    BB_GCN_SCALAR_TYPES(BB_X_NAME)
};

/// What an operand's 9-bit (or 8-bit) code names.
enum class OperandField : u32 {
    BB_GCN_OPERAND_FIELDS(BB_X_VALUE)
};

enum OperandFieldRange : u32 {
    BB_GCN_OPERAND_RANGES(BB_X_VALUE)
};

/// The field of an operand code (ranges folded to their first value).
constexpr OperandField FieldOf(u32 code) noexcept {
    if (code <= ScalarGPRMax) {
        return OperandField::ScalarGPR;
    }
    if (code >= SignedConstIntPosMin && code <= SignedConstIntPosMax) {
        return OperandField::SignedConstIntPos;
    }
    if (code >= SignedConstIntNegMin && code <= SignedConstIntNegMax) {
        return OperandField::SignedConstIntNeg;
    }
    if (code >= VectorGPRMin && code <= VectorGPRMax) {
        return OperandField::VectorGPR;
    }
    return OperandField(code);
}

/// The instruction's format in an encoding.
struct InstFormat {
    BB_GCN_INST_FORMAT_FIELDS(BB_X_MEMBER)
};

/// Applied after an operand register is read.
struct InputModifiers {
    bool neg{};
    bool neg_hi{};
    bool abs{};
    bool sext{};
};

/// Applied before the result is written. A zero multiplier means none.
struct OutputModifiers {
    bool clamp{};
    float multiplier{};
};

/// Halves of packed 16-bit operands.
struct OperandSelection {
    bool op_sel{};
    bool op_sel_hi{};
};

enum class SdwaSelector : u32 {
    BB_GCN_SDWA_SELECTORS(BB_X_VALUE)
};

enum class SdwaDstUnused : u32 {
    BB_GCN_SDWA_DST_UNUSED(BB_X_VALUE)
};

enum class DppCtrl : u16 {
    BB_GCN_DPP_CTRLS(BB_X_VALUE)
};

struct DppOperation {
    BB_GCN_DPP_OPERATION_FIELDS(BB_X_MEMBER)
};

/// `code` is a register number, a constant code or a literal.
struct InstOperand {
    BB_GCN_INST_OPERAND_FIELDS(BB_X_MEMBER)
};

// Control fields of the encodings, at their bit positions in the instruction.

struct InstControlSOPK {
    s16 simm{};
};
struct InstControlSOPP {
    s16 simm{};
};
struct InstControlVOP3 {
    BB_GCN_VOP3_FIELDS(BB_X_FIELD)
};
struct InstControlVOP3P {
    BB_GCN_VOP3P_FIELDS(BB_X_FIELD)

    bool GetOpSelHi(int index) const {
        return index == 2 ? op_sel_hi_2 : ((op_sel_hi_01 >> index) & 1) != 0;
    }
};
struct InstControlSMRD {
    BB_GCN_SMRD_FIELDS(BB_X_FIELD)
};
struct InstControlMUBUF {
    BB_GCN_MUBUF_FIELDS(BB_X_FIELD)
};
struct InstControlMTBUF {
    BB_GCN_MTBUF_FIELDS(BB_X_FIELD)
};
struct InstControlMIMG {
    BB_GCN_MIMG_FIELDS(BB_X_FIELD)
};
struct InstControlDS {
    BB_GCN_DS_FIELDS(BB_X_FIELD)
};
struct InstControlVINTRP {
    BB_GCN_VINTRP_FIELDS(BB_X_FIELD)
};
struct InstControlEXP {
    BB_GCN_EXP_FIELDS(BB_X_FIELD)
};

union InstControl {
    BB_GCN_CONTROL_MEMBERS(BB_X_ALIAS)
};
static_assert(sizeof(InstControlSOPK) == 2 && sizeof(InstControlSOPP) == 2);
static_assert(sizeof(InstControlVOP3) == 8 && sizeof(InstControlVOP3P) == 8);
static_assert(sizeof(InstControl) == 8);

/// The SDWA dword of VOPC and of VOP1/VOP2.
struct SdwaVopc {
    BB_GCN_SDWA_VOPC_FIELDS(BB_X_FIELD)
};
struct SdwaVop12 {
    BB_GCN_SDWA_VOP12_FIELDS(BB_X_FIELD)
};
union Sdwa {
    BB_GCN_SDWA_MEMBERS(BB_X_ALIAS)
};
static_assert(sizeof(SdwaVopc) == 4 && sizeof(SdwaVop12) == 4 && sizeof(Sdwa) == 4);

/// The DPP dword of VOP1/VOP2.
struct Dpp {
    BB_GCN_DPP_FIELDS(BB_X_FIELD)
};
static_assert(sizeof(Dpp) == 4);

constexpr u32 MaxSrcCount = 4;
constexpr u32 MaxDstCount = 2;

/// A decoded instruction. `opcode` is the number in `encoding`; for VOP3 that is the
/// 10-bit encoding field (the VOPC/VOP2/VOP1 forms use their own ranges), so it matches
/// GcnIsa::NumberIn(encoding, opcode) of the old decoder.
struct Inst {
    Encoding encoding{Encoding::Illegal};
    u32 opcode{};
    const char* name{""};
    InstFormat format{};
    InstControl control{};
    u32 length{}; ///< bytes, literals included
    u32 src_count{};
    u32 dst_count{};
    std::array<InstOperand, MaxSrcCount> src{};
    std::array<InstOperand, MaxDstCount> dst{};
};

/// VOP3 encoding numbers of VOPC, VOP2 and VOP1 instructions.
namespace Vop3Form {
constexpr u32 VopcFirst = 0, VopcLast = 247;
constexpr u32 Vop2First = 256, Vop2Last = 315;
constexpr u32 Vop1First = 384, Vop1Last = 469;
} // namespace Vop3Form

} // namespace GcnV2
