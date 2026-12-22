// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// Data shared by the two views of the GCN3 instruction set: gcn/isa.h (the decoder used by
// the old translator) and shader/v2/decode/isa.h (the table-driven decoder). The lists below
// carry only names, values and bit widths; each header expands them with its own types.
#pragma once

#include "gcn/xmacro.h"

// An encoding's fixed bits in its first dword; VOP2's discriminator is bit 31 clear.
#define BB_GCN_ENCODINGS(X)                                                                       \
    X(SOP1, 0x17Du << 23)                                                                         \
    X(SOPP, 0x17Fu << 23)                                                                         \
    X(SOPC, 0x17Eu << 23)                                                                         \
    X(VOP1, 0x3Fu << 25)                                                                          \
    X(VOPC, 0x3Eu << 25)                                                                          \
    X(VOP3, 0x34u << 26)                                                                          \
    X(EXP, 0x3Eu << 26)                                                                           \
    X(VOP3P, 0x33u << 26)                                                                         \
    X(VINTRP, 0x32u << 26)                                                                        \
    X(DS, 0x36u << 26)                                                                            \
    X(MUBUF, 0x38u << 26)                                                                         \
    X(MTBUF, 0x3Au << 26)                                                                         \
    X(MIMG, 0x3Cu << 26)                                                                          \
    X(SMRD, 0x18u << 27)                                                                          \
    X(SOPK, 0xBu << 28)                                                                           \
    X(SOP2, 0x2u << 30)                                                                           \
    X(VOP2, 0)

// Instruction classes, in the order the translator groups them. Not hardware-indexed.
#define BB_GCN_INST_CLASSES(X)                                                                    \
    X(Undefined) X(ScalarArith) X(ScalarAbs) X(ScalarMov) X(ScalarMovRel) X(ScalarCmp)            \
    X(ScalarSelect) X(ScalarBitLogic) X(ScalarBitManip) X(ScalarBitField) X(ScalarConv)           \
    X(ScalarExecMask) X(ScalarQuadMask) X(VectorRegMov) X(VectorMovRel) X(VectorLane)             \
    X(VectorBitLogic) X(VectorBitField32) X(VectorThreadMask) X(VectorBitField64)                 \
    X(VectorFpArith16) X(VectorFpArith32) X(VectorFpRound32) X(VectorFpField32)                   \
    X(VectorFpTran16) X(VectorFpTran32) X(VectorFpCmp16) X(VectorFpCmp32) X(VectorFpArith64)      \
    X(VectorFpRound64) X(VectorFpField64) X(VectorFpTran64) X(VectorFpCmp64)                      \
    X(VectorIntArith16) X(VectorIntArith32) X(VectorIntArith64) X(VectorIntCmp16)                 \
    X(VectorIntCmp32) X(VectorIntCmp64) X(VectorConv) X(VectorFpGraph32) X(VectorIntGraph)        \
    X(VectorMisc) X(ScalarProgFlow) X(ScalarSync) X(ScalarWait) X(ScalarCache) X(ScalarPrior)     \
    X(ScalarRegAccess) X(ScalarMsg) X(ScalarMemRd) X(ScalarMemUt) X(VectorMemBufNoFmt)            \
    X(VectorMemBufFmt) X(VectorMemBufAtomic) X(VectorMemImgNoSmp) X(VectorMemImgSmp)             \
    X(VectorMemImgUt) X(VectorMemL1Cache) X(DsIdxRd) X(DsIdxWr) X(DsIdxWrXchg) X(DsIdxCondXchg)   \
    X(DsIdxWrap) X(DsAtomicArith32) X(DsAtomicArith64) X(DsAtomicMinMax32) X(DsAtomicMinMax64)    \
    X(DsAtomicCmpSt32) X(DsAtomicCmpSt64) X(DsAtomicLogic32) X(DsAtomicLogic64) X(DsAppendCon)    \
    X(DsDataShareUt) X(DsDataShareMisc) X(GdsSync) X(GdsOrdCnt) X(VectorInterpFpCache) X(Exp)     \
    X(DbgProf)

#define BB_GCN_INST_CATEGORIES(X)                                                                 \
    X(Undefined) X(ScalarALU) X(ScalarMemory) X(VectorALU) X(VectorMemory) X(FlowControl)         \
    X(DataShare) X(VectorInterpolation) X(Export) X(DebugProfile)

#define BB_GCN_SCALAR_TYPES(X)                                                                    \
    X(Undefined) X(Any) X(Uint16) X(Uint32) X(Uint64) X(Sint16) X(Sint32) X(Sint64) X(Float16)   \
    X(Float32) X(Float64) X(Bool)

// A 9-bit (or 8-bit) operand code. The numbers are in the hardware and in the game's tables.
#define BB_GCN_OPERAND_FIELDS(X)                                                                  \
    X(ScalarGPR, 0) X(VccLo, 106) X(VccHi, 107) X(M0, 124) X(ExecLo, 126) X(ExecHi, 127)          \
    X(ConstZero, 128) X(SignedConstIntPos, 129) X(SignedConstIntNeg, 193)                         \
    X(ConstFloatPos_0_5, 240) X(ConstFloatNeg_0_5, 241) X(ConstFloatPos_1_0, 242)                 \
    X(ConstFloatNeg_1_0, 243) X(ConstFloatPos_2_0, 244) X(ConstFloatNeg_2_0, 245)                 \
    X(ConstFloatPos_4_0, 246) X(ConstFloatNeg_4_0, 247) X(Inv2Pi, 248) X(Sdwa, 249) X(Dpp, 250)   \
    X(VccZ, 251) X(ExecZ, 252) X(Scc, 253) X(LdsDirect, 254) X(LiteralConst, 255)                 \
    X(VectorGPR, 256) X(Undefined, 0xFFFFFFFF)

#define BB_GCN_OPERAND_RANGES(X)                                                                  \
    X(ScalarGPRMin, 0) X(ScalarGPRMax, 103) X(SignedConstIntPosMin, 129)                          \
    X(SignedConstIntPosMax, 192) X(SignedConstIntNegMin, 193) X(SignedConstIntNegMax, 208)        \
    X(ConstFloatMin, 240) X(VectorGPRMin, 256) X(VectorGPRMax, 511)

#define BB_GCN_SDWA_SELECTORS(X)                                                                  \
    X(Byte0, 0) X(Byte1, 1) X(Byte2, 2) X(Byte3, 3) X(Word0, 4) X(Word1, 5) X(Dword, 6)          \
    X(Invalid, 7)

#define BB_GCN_SDWA_DST_UNUSED(X)                                                                 \
    X(Pad, 0) X(Sext, 1) X(Preserve, 2) X(Invalid, 3)

#define BB_GCN_DPP_CTRLS(X)                                                                       \
    X(DppQuadPerm, 0) X(DppRowShl, 0x101) X(DppRowShr, 0x111) X(DppRowRor, 0x121)                 \
    X(DppRowMirror, 0x140) X(DppRowHalfMirror, 0x141)

#define BB_GCN_MIMG_MODIFIERS(X)                                                                  \
    X(Lod) X(LodBias) X(LodClamp) X(Derivative) X(CoarseDerivative) X(Level0) X(Pcf) X(Offset)

// Control fields of the encodings, at their bit positions in the instruction dword(s).
#define BB_GCN_VOP3_FIELDS(F)                                                                     \
    F(u64, , 8) F(u64, abs, 3) F(u64, clmp, 1) F(u64, op_sel, 4) F(u64, , 43) F(u64, omod, 2)     \
    F(u64, neg, 3)

#define BB_GCN_VOP3P_FIELDS(F)                                                                    \
    F(u64, , 8) F(u64, neg_hi, 3) F(u64, op_sel, 3) F(u64, op_sel_hi_2, 1) F(u64, clamp, 1)       \
    F(u64, , 43) F(u64, op_sel_hi_01, 2) F(u64, neg, 3)

#define BB_GCN_SMRD_FIELDS(F)                                                                     \
    F(u32, offset, 8) F(u32, imm, 1) F(u32, count, 5) F(u32, , 18)

#define BB_GCN_MUBUF_FIELDS(F)                                                                    \
    F(u64, offset, 12) F(u64, offen, 1) F(u64, idxen, 1) F(u64, glc, 1) F(u64, addr64, 1)         \
    F(u64, lds, 1) F(u64, , 37) F(u64, slc, 1) F(u64, tfe, 1) F(u64, count, 3) F(u64, size, 5)

#define BB_GCN_MTBUF_FIELDS(F)                                                                    \
    F(u64, offset, 12) F(u64, offen, 1) F(u64, idxen, 1) F(u64, glc, 1) F(u64, addr64, 1)         \
    F(u64, , 3) F(u64, dfmt, 4) F(u64, nfmt, 3) F(u64, , 28) F(u64, slc, 1) F(u64, tfe, 1)        \
    F(u64, count, 3) F(u64, size, 5)

#define BB_GCN_MIMG_FIELDS(F)                                                                     \
    F(u64, , 8) F(u64, dmask, 4) F(u64, unrm, 1) F(u64, glc, 1) F(u64, da, 1) F(u64, r128, 1)     \
    F(u64, tfe, 1) F(u64, lwe, 1) F(u64, , 7) F(u64, slc, 1) F(u64, mod, 32) F(u64, , 6)

#define BB_GCN_DS_FIELDS(F)                                                                       \
    F(u64, offset0, 8) F(u64, offset1, 8) F(u64, , 1) F(u64, gds, 1) F(u64, dual, 1)              \
    F(u64, sign, 1) F(u64, relative, 1) F(u64, stride, 1) F(u64, size, 4) F(u64, , 38)

#define BB_GCN_VINTRP_FIELDS(F)                                                                   \
    F(u32, , 8) F(u32, chan, 2) F(u32, attr, 6) F(u32, , 16)

#define BB_GCN_EXP_FIELDS(F)                                                                      \
    F(u64, en, 4) F(u64, target, 6) F(u64, compr, 1) F(u64, done, 1) F(u64, vm, 1)                \
    F(u64, reserved, 51)

#define BB_GCN_SDWA_VOPC_FIELDS(F)                                                                \
    F(u32, src0, 8) F(u32, sdst, 7) F(u32, sd, 1) F(u32, src0_sel, 3) F(u32, src0_sext, 1)        \
    F(u32, src0_neg, 1) F(u32, src0_abs, 1) F(u32, , 1) F(u32, s0, 1) F(u32, src1_sel, 3)         \
    F(u32, src1_sext, 1) F(u32, src1_neg, 1) F(u32, src1_abs, 1) F(u32, , 1) F(u32, s1, 1)

#define BB_GCN_SDWA_VOP12_FIELDS(F)                                                               \
    F(u32, src0, 8) F(u32, dst_sel, 3) F(u32, dst_u, 2) F(u32, clamp, 1) F(u32, omod, 2)          \
    F(u32, src0_sel, 3) F(u32, src0_sext, 1) F(u32, src0_neg, 1) F(u32, src0_abs, 1)              \
    F(u32, , 1) F(u32, s0, 1) F(u32, src1_sel, 3) F(u32, src1_sext, 1) F(u32, src1_neg, 1)        \
    F(u32, src1_abs, 1) F(u32, , 1) F(u32, s1, 1)

#define BB_GCN_DPP_FIELDS(F)                                                                      \
    F(u32, src0, 8) F(u32, dpp_ctrl, 9) F(u32, , 1) F(u32, fi, 1) F(u32, bc, 1)                   \
    F(u32, src0_neg, 1) F(u32, src0_abs, 1) F(u32, src1_neg, 1) F(u32, src1_abs, 1)               \
    F(u32, bank_mask, 4) F(u32, row_mask, 4)

#define BB_GCN_CONTROL_MEMBERS(F)                                                                 \
    F(InstControlSOPK, sopk) F(InstControlSOPP, sopp) F(InstControlVOP3, vop3)                    \
    F(InstControlVOP3P, vop3p) F(InstControlSMRD, smrd) F(InstControlMUBUF, mubuf)                \
    F(InstControlMTBUF, mtbuf) F(InstControlMIMG, mimg) F(InstControlDS, ds)                      \
    F(InstControlVINTRP, vintrp) F(InstControlEXP, exp)

#define BB_GCN_SDWA_MEMBERS(F) F(SdwaVopc, vopc) F(SdwaVop12, vop12)

#define BB_GCN_INST_FORMAT_FIELDS(F)                                                              \
    F(InstClass, inst_class, InstClass::Undefined)                                                \
    F(InstCategory, inst_category, InstCategory::Undefined) F(u32, src_count, 0)                  \
    F(u32, dst_count, 0) F(ScalarType, src_type, ScalarType::Undefined)                           \
    F(ScalarType, dst_type, ScalarType::Undefined)

#define BB_GCN_INST_OPERAND_FIELDS(F)                                                             \
    F(OperandField, field, OperandField::Undefined) F(ScalarType, type, ScalarType::Undefined)    \
    F(InputModifiers, input_modifier, {}) F(OutputModifiers, output_modifier, {})                 \
    F(OperandSelection, op_sel, {}) F(SdwaDstUnused, sdwa_dst, SdwaDstUnused::Invalid)            \
    F(SdwaSelector, sdwa_sel, SdwaSelector::Invalid) F(std::optional<DppOperation>, dpp, {})      \
    F(u32, code, 0xFFFFFFFF)

#define BB_GCN_DPP_OPERATION_FIELDS(F)                                                            \
    F(DppCtrl, op, DppCtrl::DppQuadPerm) F(u16, value, 0) F(bool, bc, false)                      \
    F(u8, row_mask, 0) F(u8, bank_mask, 0)

#define BB_GCN_SENDMSG_MESSAGES(X)                                                                \
    X(Interrupt, 1) X(Gs, 2) X(GsDone, 3) X(System, 15)

#define BB_GCN_SENDMSG_GS_OPS(X) X(Nop, 0) X(Cut, 1) X(Emit, 2) X(EmitCut, 3)
