// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/mem/common.h"

namespace GcnV2::Ir {

namespace {

GcnV2::InstOperand Operand(GcnV2::OperandField field, u32 code, GcnV2::ScalarType type) {
    GcnV2::InstOperand operand;
    operand.field = field;
    operand.code = code;
    operand.type = type;
    return operand;
}

} // namespace

u32 ReadSgprDword(Emitter& emitter, u32 code) {
    return emitter.ReadOperand(
        Operand(GcnV2::OperandField::ScalarGPR, code, GcnV2::ScalarType::Uint32), Type::B32);
}

u32 ReadSgprPair(Emitter& emitter, u32 code) {
    return emitter.ReadOperand(
        Operand(GcnV2::OperandField::ScalarGPR, code, GcnV2::ScalarType::Uint64), Type::B64);
}

u32 ReadVgprDword(Emitter& emitter, u32 code) {
    return emitter.ReadOperand(
        Operand(GcnV2::OperandField::VectorGPR, code, GcnV2::ScalarType::Uint32), Type::B32);
}

void AppendSgprDwords(Emitter& emitter, std::vector<u32>& args, u32 base, u32 count) {
    for (u32 i = 0; i < count; ++i) {
        args.push_back(ReadSgprDword(emitter, base + i));
    }
}

} // namespace GcnV2::Ir
