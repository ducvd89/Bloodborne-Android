// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: unknown ALU opcodes are counted by name and still define
// their destinations (or an Opaque node), so every program produces a complete SSA graph.

#include <string>
#include <string_view>
#include <vector>

#include "shader/v2/ir/defs.h"
#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

namespace {

using GcnV2::Encoding;
using GcnV2::InstCategory;

bool Is64Type(GcnV2::ScalarType type) {
    return type == GcnV2::ScalarType::Uint64 || type == GcnV2::ScalarType::Sint64 ||
           type == GcnV2::ScalarType::Float64;
}

bool IsCmpx(const GcnV2::Inst& inst) {
    const std::string_view name{inst.name};
    return name.starts_with("V_CMPX") || name.starts_with("V_CMPSX");
}

} // namespace

void Emitter::NoteUnsupported(const GcnV2::Inst& inst, const char* reason) {
    std::string text{inst.name};
    if (reason != nullptr && reason[0] != '\0') {
        text += " ";
        text += reason;
    }
    program.unsupported.push_back(std::move(text));
}

void Emitter::EmitFallback(const GcnV2::Inst& inst, const char* reason) {
    ++program.alu_unsupported;
    NoteUnsupported(inst, reason);
    // The fallback still has to define the implicit results CollectWrites promises to the SSA
    // builder. Their value is unknown, but a later read must not see a stale definition.
    if (WritesScc(inst)) {
        SetScc(Emit(Op::Undef, Type::U1, true, {}));
    }
    if (IsCmpx(inst)) {
        SetExec(Emit(Op::Undef, Type::B64, true, {}));
    }
    std::vector<u32> args;
    for (u32 i = 0; i < GcnV2::MaxSrcCount; ++i) {
        if (inst.src[i].field == GcnV2::OperandField::Undefined) {
            continue;
        }
        const Type type = Is64Type(inst.src[i].type) ? Type::B64 : Type::B32;
        args.push_back(ReadOperand(inst.src[i], type));
    }
    const GcnV2::InstOperand* dests[2] = {nullptr, nullptr};
    u32 dest_count = 0;
    if (inst.encoding == Encoding::VOP3 && inst.dst_count >= 2) {
        // VOP3B has two destinations (the vector result and the scalar carry). A compare
        // has dst_count 1 and is handled by CompareDestination below.
        for (u32 i = 0; i < 2; ++i) {
            if (inst.dst[i].field != GcnV2::OperandField::Undefined &&
                inst.dst[i].type != GcnV2::ScalarType::Undefined) {
                dests[dest_count++] = &inst.dst[i];
            }
        }
    } else if (const GcnV2::InstOperand* dest = CompareDestination(inst); dest != nullptr) {
        dests[dest_count++] = dest;
    } else {
        for (const GcnV2::InstOperand& operand : inst.dst) {
            if (operand.field != GcnV2::OperandField::Undefined &&
                operand.type != GcnV2::ScalarType::Undefined) {
                dests[dest_count++] = &operand;
                break;
            }
        }
    }
    for (u32 i = 0; i < dest_count; ++i) {
        const Type type = Is64Type(dests[i]->type) ? Type::B64 : Type::B32;
        const u32 value = program.AddOpaque(*block, inst.name, type, false, args, current_pc);
        WriteDstOperand(*dests[i], value);
    }
}

} // namespace GcnV2::Ir
