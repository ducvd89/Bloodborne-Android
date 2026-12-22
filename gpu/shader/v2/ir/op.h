// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: the operations of the SSA IR. They are the semantic core the
// ALU translator targets; the CPU interpreter (interp.cpp) and, later, the SPIR-V emitter both
// switch on this enum. Opcode flags are documented in program.h.
#pragma once

#include "common/types.h"

namespace GcnV2::Ir {

enum class Op : u16 {
    Undef,
    Const,
    Copy,
    Bitcast,
    Make64,
    Lo32,
    Hi32,
    ZeroExtend,
    SignExtend,

    // Integer arithmetic.
    IAdd,
    ISub,
    IMul,
    IMulHi, ///< high 32 bits of a 32x32 product (flags: signed)
    IMin,   ///< flags: signed
    IMax,   ///< flags: signed
    IAbs,
    INeg,

    // Floating-point arithmetic. FAdd..FLdexp use the result type (F16/F32/F64).
    FAdd,
    FSub,
    FMul,
    FFma,
    FMin,
    FMax,
    FMin3,
    FMax3,
    FMed3,
    FNeg,
    FAbs,
    FFloor,
    FCeil,
    FTrunc,
    FRndNe,
    FFract,
    FExp2,
    FLog2,
    FRcp,
    FRsqrt,
    FSqrt,
    FSin,
    FCos,
    FLdexp,
    FConvert, ///< to the result type's width
    FIsNan,
    FIsInf,
    FPClass, ///< the 10-bit AMD float class mask

    // Comparisons (result U1). FCmp: imm is FpCond; ICmp: imm is IntCond, flags: signed.
    FCmp,
    ICmp,

    // Bit operations.
    And,
    Or,
    Xor,
    Not,
    Shl,
    ShrL,
    ShrA,
    BitReverse,
    BitCount, ///< result B32
    FindLsb,  ///< result B32, -1 for zero
    FindMsb,  ///< result B32, -1 for zero
    FindSMsb, ///< result B32, -1 for zero and all ones
    Bfe,      ///< args src, offset, count; flags: signed
    Bfi,      ///< args base, insert, offset, count
    Bfm,      ///< args width, offset
    AlignBit, ///< args high, low, shift
    AlignByte,
    SadU32,   ///< |a - b| + c

    // Selection and wave masks.
    Select,      ///< args U1 condition, true value, false value
    LaneSelect,  ///< args B64 mask, true value, false value (bit `lane` of the mask)
    LaneMask,    ///< B64 -> U1 for the current lane
    /// BB_V2_LANE_REGIONS: arg B64 mask; the instructions up to LaneRegionEnd run only in the lanes
    /// whose bit is set (a structured if on the lane's bit). LaneSelects flagged
    /// FlagRegionMerge right after LaneRegionEnd are its merges: (value in the region, value before).
    LaneRegionBegin,
    LaneRegionEnd,
    Ballot,      ///< U1 per lane -> B64
    QuadMask,    ///< B64 -> B64, every group of four lanes made uniform
    Mbcnt,       ///< args add, mask; flags: FlagHigh for V_MBCNT_HI

    // Cross-lane register moves.
    ReadLane,      ///< args value, lane -> uniform value
    ReadFirstLane, ///< arg value -> uniform value of the first active lane
    WriteLane,     ///< args old value, new value, lane

    // Conversions.
    CvtFToI, ///< flags: signed; result width from the result type
    CvtFToU,
    CvtIToF, ///< flags: signed source
    CvtUToF,
    F32ToF16, ///< flags: FlagRoundZero (round toward zero)
    F16ToF32,
    Pack2xF16, ///< two F32 -> B32 as an f16 pair, round toward zero (the hardware pack)
    UnpackF16, ///< B32 -> F16; flags: FlagHigh selects the high half
    PackNormU16,
    PackNormI16,
    PackU16,
    PackI16,
    PackU8, ///< args F32 value, B32 byte index, B32 old value

    // Typed memory, export and interpolation. `imm` indexes Program::mem, whose MemInfo names
    // the operand groups; the machine encoding is not consulted after translation.
    ScalarLoad,
    BufferLoad,
    BufferStore,
    BufferAtomic,
    ImageSample,
    ImageGather,
    ImageLoad,
    ImageStore,
    ImageAtomic,
    ImageQuery,
    SharedLoad,
    SharedStore,
    SharedAtomic,
    DataAppend,
    DataConsume,
    Export,
    Interp,
    CacheOp, ///< S_DCACHE_INV, BUFFER_WBINVL1*: no result, no resource
    Barrier, ///< S_BARRIER: workgroup execution and LDS barrier (compute only)
    EmitVertex, ///< S_SENDMSG GS_EMIT: the geometry program completes a vertex
    EndPrimitive, ///< S_SENDMSG GS_CUT: the geometry program completes a primitive
    Demote,     ///< arg U1 keep: demote invocation to helper when keep is false

    Opaque, ///< an unsupported ALU node, `imm` indexes Program::opaque_names
    Nop,

    Count,
};

enum class FpCond : u8 {
    F,
    Lt,
    Eq,
    Le,
    Gt,
    Lg,
    Ge,
    O, ///< ordered: neither operand is NaN
    U,
    Tru,
    Nlt,
    Nle,
    Ngt,
    Nge,
    Nlg,
};

enum class IntCond : u8 {
    Eq,
    Ne,
    Lt,
    Le,
    Gt,
    Ge,
    F,
    Tru,
};

/// Flag bits shared by several ops.
enum OpFlags : u32 {
    FlagSigned = 1u << 0,
    FlagHigh = 1u << 1,
    FlagRoundZero = 1u << 2,
    FlagDivergent = 1u << 3,
    FlagRegionMerge = 1u << 4, ///< LaneSelect: a merge of the LaneRegion just ended (OpPhi)
};

/// The spelling used by the IR dump and the corpus report.
[[nodiscard]] const char* OpName(Op op) noexcept;

} // namespace GcnV2::Ir
