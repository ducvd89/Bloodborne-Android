// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 5: SPIR-V types, constants, SSA value materialization and the
// register values a program has on entry. SGPR entry values are ordinary wave-uniform loads
// from the user-data block; VGPR entry values are vertex attributes, an unresolved VINTRP input,
// or undef in a fragment program.
#include <algorithm>
#include <bit>
#include <cstring>

#include "shader/resource.h"
#include "shader/v2/spirv/spirv_builder.h"
#include "shader/abi_v2/ready_gpu_prep.h"

namespace GcnV2::Spirv {

Sirit::Id Builder::T(Basic basic) {
    const u32 key = u32(basic);
    if (const auto it = basic_types_.find(key); it != basic_types_.end()) {
        return it->second;
    }
    Sirit::Id id{};
    switch (basic) {
    case Basic::Bool:
        id = module_.TypeBool();
        break;
    case Basic::U8:
        module_.AddCapability(spv::Capability::Int8);
        id = module_.TypeUInt(8);
        break;
    case Basic::U16:
        module_.AddCapability(spv::Capability::Int16);
        id = module_.TypeUInt(16);
        break;
    case Basic::I16:
        module_.AddCapability(spv::Capability::Int16);
        id = module_.TypeSInt(16);
        break;
    case Basic::U32:
        id = module_.TypeUInt(32);
        break;
    case Basic::I32:
        id = module_.TypeSInt(32);
        break;
    case Basic::U64:
        module_.AddCapability(spv::Capability::Int64);
        id = module_.TypeUInt(64);
        break;
    case Basic::I64:
        module_.AddCapability(spv::Capability::Int64);
        id = module_.TypeSInt(64);
        break;
    case Basic::F16:
        module_.AddCapability(spv::Capability::Float16);
        id = module_.TypeFloat(16);
        break;
    case Basic::F32:
        id = module_.TypeFloat(32);
        break;
    case Basic::F64:
        module_.AddCapability(spv::Capability::Float64);
        id = module_.TypeFloat(64);
        break;
    }
    basic_types_.emplace(key, id);
    return id;
}

Sirit::Id Builder::Vec(Sirit::Id component, u32 count) {
    const u64 key = u64(component.value) | (u64(count) << 32);
    if (const auto it = vector_types_.find(key); it != vector_types_.end()) {
        return it->second;
    }
    const Sirit::Id id = module_.TypeVector(component, int(count));
    vector_types_.emplace(key, id);
    return id;
}

Sirit::Id Builder::Ptr(spv::StorageClass storage, Sirit::Id type) {
    const u64 key = u64(u32(storage)) | (u64(type.value) << 32);
    if (const auto it = pointer_types_.find(key); it != pointer_types_.end()) {
        return it->second;
    }
    const Sirit::Id id = module_.TypePointer(storage, type);
    pointer_types_.emplace(key, id);
    return id;
}

Sirit::Id Builder::TypeOf(Ir::Type type) {
    switch (type) {
    case Ir::Type::U1:
        return T(Basic::Bool);
    case Ir::Type::B32:
        return T(Basic::U32);
    case Ir::Type::B64:
        return T(Basic::U64);
    case Ir::Type::F16:
        return T(Basic::F16);
    case Ir::Type::F32:
        return T(Basic::F32);
    case Ir::Type::F64:
        return T(Basic::F64);
    case Ir::Type::Undefined:
        break;
    }
    return T(Basic::U32);
}

Sirit::Id Builder::SignedTypeOf(Ir::Type type) {
    switch (type) {
    case Ir::Type::B32:
        return T(Basic::I32);
    case Ir::Type::B64:
        return T(Basic::I64);
    case Ir::Type::F16:
        return T(Basic::F16);
    case Ir::Type::F32:
        return T(Basic::F32);
    case Ir::Type::F64:
        return T(Basic::F64);
    default:
        return T(Basic::Bool);
    }
}

Sirit::Id Builder::Undef(Sirit::Id type) {
    if (const auto it = undefs_.find(type.value); it != undefs_.end()) {
        return it->second;
    }
    const Sirit::Id id = module_.OpUndef(type);
    undefs_.emplace(type.value, id);
    spv_types_[id.value] = type;
    return id;
}

Sirit::Id Builder::ConstInt(Sirit::Id type, u64 bits) {
    const auto key = std::pair<u32, u64>{type.value, bits};
    if (const auto it = constants_.find(key); it != constants_.end()) {
        return it->second;
    }
    Sirit::Id id{};
    if (type.value == T(Basic::Bool).value) {
        id = bits != 0 ? module_.ConstantTrue(type) : module_.ConstantFalse(type);
    } else if (type.value == T(Basic::U64).value || type.value == T(Basic::I64).value ||
               IsDeclared(type, Basic::F64)) {
        id = module_.Constant(type, std::uint64_t(bits));
    } else {
        // A 32-bit integer, a half, or a float: the literal is the raw word.
        id = module_.Constant(type, std::uint32_t(bits));
    }
    constants_.emplace(key, id);
    spv_types_[id.value] = type;
    const_bits_.emplace(id.value,
                        std::pair<u64, u32>{type.value == T(Basic::Bool).value ? (bits != 0 ? 1 : 0)
                                                                              : bits,
                                            BasicWidth(type)});
    if (type.value == T(Basic::U32).value) {
        const_words_.emplace(id.value, u32(bits));
    }
    return id;
}

Sirit::Id Builder::ConstU32(u32 value) {
    return ConstInt(T(Basic::U32), value);
}

bool Builder::WordConstant(Sirit::Id value, u32& bits) const {
    const auto it = const_words_.find(value.value);
    if (it == const_words_.end()) {
        return false;
    }
    bits = it->second;
    return true;
}

bool Builder::ConstantOf(Sirit::Id value, u64& bits, u32& width) const {
    const auto it = const_bits_.find(value.value);
    if (it == const_bits_.end()) {
        return false;
    }
    bits = it->second.first;
    width = it->second.second;
    return true;
}

Sirit::Id Builder::AddU32(Sirit::Id left, Sirit::Id right) {
    u32 a = 0;
    u32 b = 0;
    if (WordConstant(left, a) && WordConstant(right, b)) {
        return ConstU32(a + b);
    }
    return module_.OpIAdd(T(Basic::U32), left, right);
}

Sirit::Id Builder::MulU32(Sirit::Id left, Sirit::Id right) {
    u32 a = 0;
    u32 b = 0;
    if (WordConstant(left, a) && WordConstant(right, b)) {
        return ConstU32(a * b);
    }
    return module_.OpIMul(T(Basic::U32), left, right);
}

bool Builder::UserDataSlot(u32 index, u32& slot) const {
    if (index >= ::Shader::NUM_USER_DATA_REGS || (user_data_mask_ & (1u << index)) == 0) {
        return false;
    }
    const u32 rank = std::popcount(user_data_mask_ & ((1u << index) - 1u));
    slot = user_data_vertex_ ? ::Shader::NUM_USER_DATA_REGS - 1u - rank : rank;
    return true;
}

Sirit::Id Builder::UserDataWord(u32 index) {
    if (ready_ != nullptr) {
        if (index >= 16) {
            Fail("ready_ud", "user-data register outside the Ready push block");
            return ConstU32(0);
        }
        if (IsAuxReadyStage()) {
            return module_.OpLoad(T(Basic::U32), ready_aux_ud_vars_[index]);
        }
        if (ready_->gpu_flat_prep) {
            const u32 base = IsVertexClass(stage_)
                                 ? Shader::AbiV2::ReadyGpuRowVsUdOffset(ready_->multistage)
                                 : Shader::AbiV2::ReadyGpuRowPsUdOffset(ready_->multistage);
            return ReadyRowWord(base + index * 4u);
        }
        return module_.OpLoad(T(Basic::U32), module_.OpAccessChain(
            Ptr(spv::StorageClass::PushConstant, T(Basic::U32)), PushData(),
            ConstU32(IsVertexClass(stage_) ? 0u : 1u), ConstU32(index)));
    }
    u32 slot = 0;
    if (UserDataSlot(index, slot)) {
        if (table_) {
            return TableWord(4u + slot);
        }
        const Sirit::Id pointer = module_.OpAccessChain(
            Ptr(spv::StorageClass::PushConstant, T(Basic::U32)), PushData(), ConstU32(4u),
            ConstU32(slot));
        return module_.OpLoad(T(Basic::U32), pointer);
    }
    if (table_) {
        // Outside the packed mask: the row's flat entry, not a set-0 user-data descriptor.
        return FlatWord(index);
    }
    const Sirit::Id pointer = module_.OpAccessChain(
        Ptr(spv::StorageClass::StorageBuffer, T(Basic::U32)), UserDataVar(), ConstU32(0),
        ConstU32(index));
    return module_.OpLoad(T(Basic::U32), pointer);
}

Sirit::Id Builder::ConstU64(u64 value) {
    return ConstInt(T(Basic::U64), value);
}

Sirit::Id Builder::SpecConstantU32(u32 spec_id) {
    if (const auto it = spec_constants_.find(spec_id); it != spec_constants_.end()) {
        return it->second;
    }
    // The default is the id: Sirit merges identical OpSpecConstant words, and two ids must stay
    // two declarations. The pipeline overrides every value from the draw's color state.
    const Sirit::Id id{module_.SpecConstant(T(Basic::U32), spec_id)};
    module_.Decorate(id, spv::Decoration::SpecId, spec_id);
    spec_constants_.emplace(spec_id, id);
    spv_types_[id.value] = T(Basic::U32);
    return id;
}

Sirit::Id Builder::ConstBool(bool value) {
    return ConstInt(T(Basic::Bool), value ? 1 : 0);
}

Sirit::Id Builder::ConstF32(float value) {
    return ConstInt(T(Basic::F32), std::bit_cast<u32>(value));
}

Sirit::Id Builder::SpvTypeOf(Sirit::Id value) const {
    const auto it = spv_types_.find(value.value);
    return it == spv_types_.end() ? Sirit::Id{} : it->second;
}

Sirit::Id Builder::NoteType(Sirit::Id value, Sirit::Id type) {
    if (value.value != 0 && type.value != 0) {
        spv_types_[value.value] = type;
    }
    return value;
}

bool Builder::IsDeclared(Sirit::Id type, Basic basic) const {
    const auto it = basic_types_.find(u32(basic));
    return it != basic_types_.end() && it->second.value == type.value;
}

u32 Builder::BasicWidth(Sirit::Id type) const {
    for (u32 i = 0; i <= u32(Basic::F64); ++i) {
        const auto it = basic_types_.find(i);
        if (it == basic_types_.end() || it->second.value != type.value) {
            continue;
        }
        switch (Basic(i)) {
        case Basic::Bool: return 1;
        case Basic::U8: return 8;
        case Basic::U16:
        case Basic::I16:
        case Basic::F16: return 16;
        case Basic::U32:
        case Basic::I32:
        case Basic::F32: return 32;
        case Basic::U64:
        case Basic::I64:
        case Basic::F64: return 64;
        }
    }
    return 0;
}

Sirit::Id Builder::As(Sirit::Id value, Sirit::Id type) {
    const Sirit::Id from = SpvTypeOf(value);
    if (value.value == 0 || from.value == 0 || from.value == type.value) {
        return value;
    }
    u64 bits = 0;
    u32 width = 0;
    const bool constant = ConstantOf(value, bits, width);
    if (from.value == T(Basic::Bool).value) {
        // A predicate is not bit-castable to a number: materialize the 0/1 value instead.
        // The one of a float type is 1.0, not the raw word 1 (the smallest denormal).
        Sirit::Id one = ConstInt(type, 1);
        if (type.value == T(Basic::F32).value) {
            one = ConstF32(1.0f);
        } else if (IsDeclared(type, Basic::F64)) {
            one = ConstInt(type, std::bit_cast<u64>(1.0));
        } else if (type.value == T(Basic::F16).value) {
            one = ConstInt(type, 0x3c00u);
        }
        if (constant) {
            return bits != 0 ? one : ConstInt(type, 0);
        }
        const Sirit::Id result = module_.OpSelect(type, value, one, ConstInt(type, 0));
        spv_types_[result.value] = type;
        return result;
    }
    if (type.value == T(Basic::Bool).value) {
        if (constant) {
            return ConstBool(bits != 0);
        }
        const Sirit::Id zero = ConstInt(from, 0);
        const Sirit::Id result = module_.OpINotEqual(type, value, zero);
        spv_types_[result.value] = type;
        return result;
    }
    const u32 from_width = BasicWidth(from);
    const u32 type_width = BasicWidth(type);
    if (from_width != 0 && type_width != 0 && from_width != type_width) {
        // OpBitcast cannot change the total bit width. Refuse instead of relying on the
        // validator to reject the module: a width mismatch means the caller has the wrong IR type.
        Fail("bitcast_width", std::to_string(from_width) + "->" + std::to_string(type_width));
        return value;
    }
    if (constant && width != 0 && width == type_width) {
        // Bitcasting a constant is a constant of the target type: the mask arithmetic of a
        // narrowed EXEC folds instead of running a 64-bit OpUConvert per use.
        return ConstInt(type, bits);
    }
    // bitcast(bitcast(x)): x itself while the same label still sees its definition. Common with
    // B32 IR values whose natural SPIR-V form is a float (a varying, a texel, a select). An
    // origin defined inside a selection does not dominate the merge, hence the label epoch.
    const auto origin = bitcast_origin_.find(value.value);
    if (origin != bitcast_origin_.end() && origin->second.second == label_epoch_ &&
        SpvTypeOf(origin->second.first).value == type.value) {
        return origin->second.first;
    }
    const Sirit::Id result = module_.OpBitcast(type, value);
    spv_types_[result.value] = type;
    bitcast_origin_[result.value] = {value, label_epoch_};
    return result;
}

Sirit::Id Builder::AsU32(Sirit::Id value) {
    return As(value, T(Basic::U32));
}

Sirit::Id Builder::AsI32(Sirit::Id value) {
    return As(value, T(Basic::I32));
}

Sirit::Id Builder::AsU64(Sirit::Id value) {
    return As(value, T(Basic::U64));
}

Sirit::Id Builder::AsI64(Sirit::Id value) {
    return As(value, T(Basic::I64));
}

Sirit::Id Builder::AsF32(Sirit::Id value) {
    return As(value, T(Basic::F32));
}

Sirit::Id Builder::AsF64(Sirit::Id value) {
    return As(value, T(Basic::F64));
}

Sirit::Id Builder::AsF16(Sirit::Id value) {
    return As(value, T(Basic::F16));
}

Sirit::Id Builder::BoolToU32(Sirit::Id value) {
    if (SpvTypeOf(value).value == T(Basic::U32).value) {
        return value;
    }
    u64 bits = 0;
    u32 width = 0;
    if (ConstantOf(value, bits, width) && width == 1) {
        return ConstU32(bits != 0 ? 1 : 0);
    }
    const Sirit::Id result =
        module_.OpSelect(T(Basic::U32), value, ConstU32(1), ConstU32(0));
    spv_types_[result.value] = T(Basic::U32);
    return result;
}

Sirit::Id Builder::U32ToBool(Sirit::Id value) {
    u64 bits = 0;
    u32 width = 0;
    if (ConstantOf(value, bits, width) && width == 32) {
        return ConstBool(bits != 0);
    }
    const Sirit::Id result = module_.OpINotEqual(T(Basic::Bool), AsU32(value), ConstU32(0));
    spv_types_[result.value] = T(Basic::Bool);
    return result;
}

Sirit::Id Builder::Value(u32 id) {
    if (id == Ir::NoValue || id >= values_.size()) {
        ++forward_missing_;
        return Undef(T(Basic::U32));
    }
    if (value_ready_[id] != 0) {
        if (state_machine_ && id < sm_spill_.size() && sm_spill_[id] != 0 &&
            current_block_ != Ir::NoBlock && program_.Value(id).block != current_block_) {
            // The state machine's switch is the only predecessor of a case block, so a value
            // defined in another block is not dominated by its definition in the emitted CFG.
            const Sirit::Id type = TypeOf(program_.Value(id).type);
            return NoteType(module_.OpLoad(type, sm_spill_vars_[id]), type);
        }
        return values_[id];
    }
    if (program_.Value(id).kind == Ir::ValueKind::Entry) {
        MaterializeEntry(id);
        if (value_ready_[id] != 0) {
            return values_[id];
        }
    }
    if (id < lazy_sharp_state_.size() && lazy_sharp_state_[id] == 1) {
        // BB_V2_READY_LAZY_SHARP: the descriptor S_LOAD was left out of its guest position
        // because its only use is one image's T#/S# operand. Emit it here, where the use is
        // (the image's hash-fallback arm), so a draw with a CPU index never reads it.
        EmitLazySharpValue(id);
        if (value_ready_[id] != 0) {
            return values_[id];
        }
    }
    ++forward_missing_;
    if (missing_id_ == Ir::NoValue) {
        missing_id_ = id;
        const Ir::ValueInfo& info = program_.Value(id);
        missing_what_ = "phase " + phase_ + " value " + std::to_string(id) + " kind " +
                        std::to_string(u32(info.kind)) + " block " +
                        std::to_string(info.block) + " type " + Ir::TypeName(info.type) +
                        " used before definition";
    }
    return Undef(TypeOf(program_.Value(id).type));
}

Sirit::Id Builder::ValueOrUndef(u32 id) {
    return Value(id);
}

void Builder::SetValue(u32 id, Sirit::Id spv, Sirit::Id type) {
    if (id == Ir::NoValue || id >= values_.size()) {
        return;
    }
    if (stage_ != Stage::Compute && subgroup_size_ == 32 && live_mask_.value != 0 &&
        type.value == T(Basic::U64).value && program_.Value(id).kind != Ir::ValueKind::Phi &&
        id < wave_masks_.size() && wave_masks_[id]) {
        // Fragment helpers need EXEC bits for derivative calculations; ballot participation
        // is not guaranteed for helpers. Preserve low32 there, but scalar zero tests below
        // only wait for participating lanes. Other graphics stages use the entry live mask.
        // Phi incoming masks are already clipped; emitting ALU between OpPhi is invalid and
        // would also replace the ID that deferred phi patching must retain.
        spv = module_.OpBitwiseAnd(type, spv,
            stage_ == Stage::Fragment ? ConstU64(0xffffffffu) : live_mask_);
    }
    if (stage_ != Stage::Compute && subgroup_size_ == 32 &&
        type.value == T(Basic::U32).value && program_.Value(id).kind != Ir::ValueKind::Phi &&
        id < wave_masks_.size() && wave_masks_[id] == 4) {
        // A logical wave32 has no high mask word, including a complemented saved high word.
        spv = ConstU32(0);
    }
    values_[id] = spv;
    value_types_[id] = type;
    value_ready_[id] = 1;
    if (spv.value != 0 && type.value != 0) {
        spv_types_[spv.value] = type;
    }
    if (state_machine_ && id < sm_spill_.size() && sm_spill_[id] != 0 &&
        current_block_ != Ir::NoBlock) {
        const Ir::ValueInfo& info = program_.Value(id);
        // Phis are stored by the predecessor's terminator; every other spilled value is
        // written where the IR defines it, including values materialized by an instruction
        // without being the machine instruction's own result (SCC/EXEC of a VOPC, for one).
        if (info.kind == Ir::ValueKind::Inst && info.block == current_block_) {
            // A value may be represented in a natural SPIR-V type (a float select) while the
            // spill variable holds the IR's bit type; store the same bits as that type.
            module_.OpStore(sm_spill_vars_[id], As(spv, TypeOf(info.type)));
        }
    }
}

Sirit::Id Builder::EntryValueOfVar(u32 var, Ir::Type type) {
    if (var != Ir::NoVar) {
        for (u32 id = 0; id < program_.values.size(); ++id) {
            const Ir::ValueInfo& value = program_.values[id];
            if (value.kind == Ir::ValueKind::Entry && value.var == var) {
                return Value(id);
            }
        }
    }
    return Undef(TypeOf(type));
}

bool Builder::EntryReachesLiveInst(u32 entry_id) const {
    if (entry_id >= program_.values.size()) {
        return true;
    }
    const auto is_control_var = [](u32 var_id) noexcept {
        if (var_id == Ir::NoVar) {
            return false;
        }
        const Ir::VarKind kind = Ir::VariableOf(var_id).kind;
        return kind == Ir::VarKind::Scc || kind == Ir::VarKind::Vcc || kind == Ir::VarKind::Exec;
    };
    std::vector<u8> visited(program_.values.size(), 0);
    visited[entry_id] = 1;
    bool changed = true;
    while (changed) {
        changed = false;
        for (const auto& block : program_.blocks) {
            for (const auto& phi : block.phis) {
                bool hits = false;
                for (const u32 inc : program_.Incoming(phi)) {
                    if (inc < visited.size() && visited[inc] != 0) {
                        hits = true;
                        break;
                    }
                }
                if (!hits) {
                    continue;
                }
                if (is_control_var(phi.var)) {
                    return true;
                }
                if (phi.result != Ir::NoValue && phi.result < visited.size() &&
                    visited[phi.result] == 0) {
                    visited[phi.result] = 1;
                    changed = true;
                }
            }
            for (const auto& inst : block.insts) {
                bool hits = false;
                const auto args = program_.Args(inst);
                if (Ir::IsMemoryOp(inst.op) && inst.imm < program_.mem.size() &&
                    IsLoweredStageInst(inst, program_.mem[inst.imm])) {
                    // Lowered stage I/O (HS factor stores, ES/GS ring loads & stores) never
                    // evaluates its elided V# resource or system-SGPR soffset via Value().
                    const Ir::MemInfo& mem = program_.mem[inst.imm];
                    if (mem.kind == Ir::MemKind::BufferStore) {
                        for (u32 w = 0; mem.data_arg != Ir::NoArg && w < mem.data_words &&
                                        mem.data_arg + w < args.size();
                             ++w) {
                            const u32 arg = args[mem.data_arg + w];
                            if (arg < visited.size() && visited[arg] != 0) {
                                hits = true;
                                break;
                            }
                        }
                        if (!hits && stage_ == Stage::Hull && mem.address_arg != Ir::NoArg &&
                            mem.address_arg < args.size()) {
                            const u32 arg = args[mem.address_arg];
                            if (arg < visited.size() && visited[arg] != 0) {
                                hits = true;
                            }
                        }
                    } else if (mem.kind == Ir::MemKind::BufferLoad && stage_ == Stage::Geometry) {
                        const u32 vertex_arg = (mem.flags & Ir::MemIdxen) != 0 ? mem.index_arg
                                             : (mem.flags & Ir::MemOffen) != 0 ? mem.address_arg
                                                                               : Ir::NoArg;
                        if (vertex_arg != Ir::NoArg && vertex_arg < args.size() &&
                            args[vertex_arg] < visited.size() &&
                            visited[args[vertex_arg]] != 0) {
                            hits = true;
                        }
                    }
                } else {
                    for (const u32 arg : args) {
                        if (arg < visited.size() && visited[arg] != 0) {
                            hits = true;
                            break;
                        }
                    }
                }
                if (!hits) {
                    continue;
                }
                if (inst.op != Ir::Op::Copy && inst.op != Ir::Op::Bitcast) {
                    return true;
                }
                if (inst.result == Ir::NoValue ||
                    is_control_var(program_.Value(inst.result).var)) {
                    return true;
                }
                if (inst.result < visited.size() && visited[inst.result] == 0) {
                    visited[inst.result] = 1;
                    changed = true;
                }
            }
        }
    }
    return false;
}

void Builder::MaterializeEntry(u32 id) {
    const Ir::ValueInfo& value = program_.Value(id);
    const Sirit::Id type = TypeOf(value.type);
    if (value.var == Ir::NoVar) {
        SetValue(id, Undef(type), type);
        return;
    }
    const Ir::VarRef var = Ir::VariableOf(value.var);
    switch (var.kind) {
    case Ir::VarKind::Exec:
        // A wave starts with EXEC = the lanes it was launched with, not all 64: a vertex wave
        // holds as many vertices as the hardware packed, a compute wave as many threads as the
        // group has. An all-ones entry keeps the bits of absent lanes, which no ballot ever
        // clears, so a loop that ends when EXEC is empty runs to its counted bound instead
        // (inFAMOUS skinning: 5824 iterations per vertex instead of a few). The fragment stage
        // keeps all ones: GCN counts its helper lanes in EXEC, and whether a helper invocation
        // takes part in a Vulkan ballot is not guaranteed. Emitted in the entry block, where
        // every invocation is active.
        if (stage_ != Stage::Fragment && value.type == Ir::Type::B64) {
            SetValue(id, BallotMask(ConstBool(true)), type);
            return;
        }
        SetValue(id, ConstInt(type, value.entry_bits), type);
        return;
    case Ir::VarKind::Vcc:
    case Ir::VarKind::Scc:
    case Ir::VarKind::M0:
        SetValue(id, ConstInt(type, value.entry_bits), type);
        return;
    case Ir::VarKind::Sgpr: {
        if (value.type != Ir::Type::B32) {
            SetValue(id, Undef(type), type);
            return;
        }
        if (IsVertexClass(stage_) && vertex_ != nullptr) {
            // The old prologue overwrites the base vertex/instance user-data registers with the
            // Vulkan draw parameters before the program runs (translate.cpp EmitPrologue): the
            // draw's user-data copy is not the value the shader reads.
            if (var.index == vertex_->base_vertex_sgpr) {
                SetValue(id, VertexBuiltin(spv::BuiltIn::BaseVertex), type);
                return;
            }
            if (var.index == vertex_->base_instance_sgpr) {
                SetValue(id, VertexBuiltin(spv::BuiltIn::BaseInstance), type);
                return;
            }
        }
        if (stage_ == Stage::Compute && compute_ != nullptr &&
            var.index >= compute_->user_data_dwords) {
            // The system SGPRs after the user data start with the workgroup ids, one per
            // enabled TGID dimension in X, Y, Z order (old frontend, translate.cpp:325-333).
            // Anything after them (GDS base, scratch) is not modelled by this slice and stays
            // undefined rather than reading a user-data word that is not there.
            u32 ordinal = u32(var.index) - compute_->user_data_dwords;
            for (u32 dim = 0; dim < 3; ++dim) {
                if (!compute_->tgid_enable[dim]) {
                    continue;
                }
                if (ordinal == 0) {
                    SetValue(id, ComputeBuiltin(spv::BuiltIn::WorkgroupId, dim), type);
                    return;
                }
                --ordinal;
            }
            SetValue(id, Undef(type), type);
            return;
        }
        if (ready_ != nullptr && var.index >= ::Shader::NUM_USER_DATA_REGS &&
            !EntryReachesLiveInst(id)) {
            SetValue(id, ConstU32(0), type);
            return;
        }
        SetValue(id, UserDataWord(var.index), type);
        return;
    }
    case Ir::VarKind::Vgpr: {
        if (value.type != Ir::Type::B32) {
            SetValue(id, Undef(type), type);
            return;
        }
        if (stage_ == Stage::Compute) {
            // V0..V2 are the local invocation id, as the old frontend's compute prologue.
            SetValue(id, var.index < 3
                              ? ComputeBuiltin(spv::BuiltIn::LocalInvocationId, var.index)
                              : Undef(type),
                     type);
            return;
        }
        if (stage_ == Stage::Geometry) {
            // The old frontend's geometry prologue (translate.cpp, Geometry): V0..V6 carry the
            // ES vertex offsets of the input primitive, at most one per vertex with adjacency;
            // V2 is the primitive id instead. The offset is the vertex's index within the
            // primitive (v2 skips 2), which the ES-ring loads add to the ring address.
            u32 max_vgpr = 0;
            switch (geometry_->in_primitive) {
            case GeometryInputPrimitive::Points:
                max_vgpr = 0;
                break;
            case GeometryInputPrimitive::Lines:
                max_vgpr = 1;
                break;
            case GeometryInputPrimitive::LinesAdjacency:
                max_vgpr = 4;
                break;
            case GeometryInputPrimitive::Triangles:
                max_vgpr = 3;
                break;
            case GeometryInputPrimitive::TrianglesAdjacency:
                max_vgpr = 6;
                break;
            }
            Sirit::Id value = Undef(type);
            if (var.index == 2) {
                value = module_.OpLoad(T(Basic::U32), TessPrimitiveIdVar());
            } else if (var.index <= max_vgpr) {
                value = ConstU32(var.index < 2 ? var.index : var.index - 1);
            }
            SetValue(id, value, type);
            return;
        }
        if (stage_ == Stage::Hull) {
            // The old frontend's hull prologue (translate.cpp, TessellationControl): V0 is the
            // primitive id; V1 packs the patch id within the group (0, one patch per Vulkan
            // invocation) in bits 0-7 and the output control point id in bits 8-12. The
            // passthrough shader runs as a single invocation, which the old frontend pins to 0.
            Sirit::Id value{};
            switch (var.index) {
            case 0:
                value = module_.OpLoad(T(Basic::U32), TessPrimitiveIdVar());
                break;
            case 1:
                value = TessPassthrough()
                            ? ConstU32(0)
                            : module_.OpShiftLeftLogical(
                                  T(Basic::U32),
                                  module_.OpLoad(T(Basic::U32), TessInvocationIdVar()),
                                  ConstU32(8));
                break;
            default:
                value = Undef(type);
                break;
            }
            SetValue(id, value, type);
            return;
        }
        if (stage_ == Stage::Domain) {
            // The old frontend's tessellation-evaluation prologue: V0/V1 are the tessellation
            // coordinates, V2 the patch id within the group (0 here, one patch per Vulkan
            // invocation) and V3 the primitive id (translate.cpp, TessellationEval).
            Sirit::Id value{};
            switch (var.index) {
            case 0:
            case 1: {
                const Sirit::Id pointer = module_.OpAccessChain(
                    Ptr(spv::StorageClass::Input, T(Basic::F32)), TessCoordVar(),
                    ConstU32(var.index));
                value = module_.OpBitcast(T(Basic::U32),
                                          module_.OpLoad(T(Basic::F32), pointer));
                break;
            }
            case 2:
                value = ConstU32(0);
                break;
            case 3:
                value = module_.OpLoad(T(Basic::U32), TessPrimitiveIdVar());
                break;
            default:
                value = Undef(type);
                break;
            }
            SetValue(id, value, type);
            return;
        }
        if (stage_ == Stage::Fragment) {
            // The old frontend's fragment prologue writes the SPI_PS_INPUT_ADDR allocations into
            // the first VGPRs (translate.cpp, EmitPrologue); VGPRs it leaves alone stay undef.
            SetValue(id, FragmentInputValue(var.index), type);
            return;
        }
        if (!IsVertexClass(stage_)) {
            SetValue(id, Undef(type), type);
            return;
        }
        SetValue(id, VertexInputValue(var.index), type);
        return;
    }
    }
    SetValue(id, Undef(type), type);
}

Sirit::Id Builder::VertexInputValue(u32 vgpr) {
    if (vertex_ != nullptr && !vertex_->pulled.empty() && vertex_pull_fn_.value != 0) {
        // BB_V2_READY_VERTEX_PULL: the same precedence over the loads the module makes itself.
        for (u32 i = u32(vertex_->pulled.size()); i-- > 0;) {
            const auto& a = vertex_->pulled[i];
            if (vgpr >= a.dest_vgpr && vgpr - a.dest_vgpr < 4) {
                return PulledVertexComponent(i, vgpr - a.dest_vgpr);
            }
        }
    }
    if (vertex_ != nullptr) {
        // The fetch shader's stores win over the prologue: a program's first reads see the
        // attribute the V# load wrote, and an attribute that overlaps v0..v3 hides the id the
        // prologue wrote there (EmitFetch runs after EmitPrologue in translate.cpp).
        for (auto it = vertex_->attributes.rbegin(); it != vertex_->attributes.rend(); ++it) {
            if (vgpr < it->dest_vgpr || vgpr - it->dest_vgpr >= 4) {
                continue;
            }
            const u32 selector = u32(it->swizzle.array[vgpr - it->dest_vgpr]);
            if (selector == u32(Gcn::CompSwizzle::Zero)) {
                return ConstU32(0);
            }
            if (selector == u32(Gcn::CompSwizzle::One)) {
                return ConstU32(0x3F800000u); // 1.0f
            }
            if (selector < u32(Gcn::CompSwizzle::Red)) {
                // The V#'s reserved selects 2 and 3 read zero: the old ApplySwizzle shuffles
                // them out of the constant vector, whose third and fourth lanes are zero.
                return ConstU32(0);
            }
            return AsU32(VertexAttributeComponent(*it, selector - u32(Gcn::CompSwizzle::Red)));
        }
        const Sirit::Id u32_type = T(Basic::U32);
        switch (vgpr) {
        case 0: {
            const Sirit::Id vertex_id = VertexBuiltin(spv::BuiltIn::VertexIndex);
            if (!vertex_->subtract_base_vertex) {
                return vertex_id;
            }
            return module_.OpISub(u32_type, vertex_id, VertexBuiltin(spv::BuiltIn::BaseVertex));
        }
        case 1:
        case 2: {
            const u32 ordinal = vgpr - 1;
            if (vertex_->num_input_vgprs <= ordinal) {
                return Undef(u32_type);
            }
            const u32 step_rate = vgpr == 1 ? vertex_->step_rate_0 : vertex_->step_rate_1;
            if (step_rate == 0) {
                return ConstU32(0);
            }
            return module_.OpUDiv(u32_type, VertexBuiltin(spv::BuiltIn::InstanceIndex),
                                  ConstU32(step_rate));
        }
        case 3: {
            if (vertex_->num_input_vgprs <= 2) {
                return Undef(u32_type);
            }
            const Sirit::Id instance_id = VertexBuiltin(spv::BuiltIn::InstanceIndex);
            if (!vertex_->subtract_base_instance) {
                return instance_id;
            }
            return module_.OpISub(u32_type, instance_id,
                                  VertexBuiltin(spv::BuiltIn::BaseInstance));
        }
        default:
            // Neither the fetch shader nor the prologue writes this register.
            return Undef(u32_type);
        }
    }
    // No draw state (a synthetic module, the shadow translator): the old generic attribute
    // form, location = vgpr / 4.
    const Sirit::Id input = VertexInputVar(vgpr);
    const Sirit::Id pointer = module_.OpAccessChain(Ptr(spv::StorageClass::Input, T(Basic::F32)),
                                                    input, ConstU32(vgpr & 3));
    const Sirit::Id component = module_.OpLoad(T(Basic::F32), pointer);
    return NoteType(module_.OpBitcast(T(Basic::U32), component), T(Basic::U32));
}

} // namespace GcnV2::Spirv
