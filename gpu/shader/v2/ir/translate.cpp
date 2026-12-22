// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/emitter.h"

#include <string_view>

namespace GcnV2::Ir {

void Emitter::TranslateInstruction(const GcnV2::Inst& inst) {
    switch (inst.format.inst_category) {
    case GcnV2::InstCategory::ScalarALU: {
        const size_t before = program.unsupported.size();
        TranslateScalar(inst);
        if (program.unsupported.size() == before) {
            ++program.alu_translated;
        }
        return;
    }
    case GcnV2::InstCategory::VectorALU: {
        const size_t before = program.unsupported.size();
        TranslateVector(inst);
        if (program.unsupported.size() == before) {
            ++program.alu_translated;
        }
        return;
    }
    case GcnV2::InstCategory::ScalarMemory:
    case GcnV2::InstCategory::VectorMemory:
    case GcnV2::InstCategory::DataShare:
    case GcnV2::InstCategory::VectorInterpolation:
    case GcnV2::InstCategory::Export:
        EmitMemory(inst);
        return;
    case GcnV2::InstCategory::FlowControl:
        // S_BARRIER is real workgroup synchronization; dropping it silently let LDS
        // producers and consumers race. Branch and wait state is the CFG's or ordering's
        // and stays out of the IR.
        if (std::string_view(inst.name) == "S_BARRIER") {
            if (block != nullptr) {
                program.AddVoid(*block, Op::Barrier, {}, 0, 0, current_pc);
            } else {
                ++program.control_ignored;
            }
            return;
        }
        // S_SENDMSG carries the geometry program's EmitVertex/Cut. The message is the low
        // nibble and the GS operation the next two bits (SendMsgSimm); GS_DONE has no
        // lowering and everything else (interrupts, system messages) is outside the subset.
        if (std::string_view(inst.name) == "S_SENDMSG") {
            if (block == nullptr) {
                ++program.control_ignored;
                return;
            }
            const u32 simm = u32(u16(inst.control.sopp.simm));
            const u32 message = simm & 0xFu;
            const u32 operation = (simm >> 4) & 0x3u;
            if (message == 2) { // GS
                if (operation == 2 || operation == 3) {
                    program.AddVoid(*block, Op::EmitVertex, {}, 0, 0, current_pc);
                }
                if (operation == 1 || operation == 3) {
                    program.AddVoid(*block, Op::EndPrimitive, {}, 0, 0, current_pc);
                }
                return;
            }
            if (message == 3) { // GS_DONE: the program is about to end
                return;
            }
            program.unsupported.emplace_back(std::string(inst.name) + " message " +
                                             std::to_string(message));
            ++program.control_ignored;
            return;
        }
        ++program.control_ignored;
        return;
    case GcnV2::InstCategory::DebugProfile:
        ++program.control_ignored;
        return;
    default:
        if (inst.encoding == GcnV2::Encoding::SMRD || inst.encoding == GcnV2::Encoding::MUBUF ||
            inst.encoding == GcnV2::Encoding::MTBUF || inst.encoding == GcnV2::Encoding::MIMG ||
            inst.encoding == GcnV2::Encoding::DS || inst.encoding == GcnV2::Encoding::EXP ||
            inst.encoding == GcnV2::Encoding::VINTRP) {
            EmitMemory(inst);
            return;
        }
        ++program.other_nodes;
        return;
    }
}

u32 Emitter::ApplyOutputModifiers(const GcnV2::Inst& inst, u32 value) {
    const Type type = program.Value(value).type;
    if (!IsFloat(type) || type == Type::F16) {
        return value;
    }
    const auto& output = inst.dst[0].output_modifier;
    const bool is_64 = type == Type::F64;
    if (output.multiplier != 0.0f) {
        const u32 multiplier = is_64 ? ConstF64(f64(output.multiplier))
                                     : ConstF32(output.multiplier);
        value = Emit(Op::FMul, type, program.Value(value).uniform, {value, multiplier},
                     current_pc);
    }
    if (output.clamp) {
        const u32 zero = is_64 ? ConstF64(0.0) : ConstF32(0.0f);
        const u32 one = is_64 ? ConstF64(1.0) : ConstF32(1.0f);
        value = Emit(Op::FMax, type, program.Value(value).uniform, {value, zero}, current_pc);
        value = Emit(Op::FMin, type, program.Value(value).uniform, {value, one}, current_pc);
    }
    return value;
}

} // namespace GcnV2::Ir
