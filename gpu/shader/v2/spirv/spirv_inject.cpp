// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bine shader injections: the DSL's statements as SPIR-V inside a v2 vertex module. The emitter
// runs after EmitVertexEpilogue, so `clip` is the final clip-space position; it writes the same
// built-in back. Variables are SSA values (the injection has no branches), and the push block is
// declared here from Shader::AbiV2::ModPushData.
#include <array>
#include <functional>
#include <vector>

#include <spirv/unified1/GLSL.std.450.h>
#include <spirv/unified1/spirv.hpp11>

#include "shader/abi_v2/mod_params.h"
#include "shader/v2/inject.h"
#include "shader/v2/spirv/spirv_builder.h"

namespace GcnV2::Spirv {

namespace {

struct InjectValue {
    Sirit::Id id{};
    Inject::Type type = Inject::Type::Float;
};

} // namespace

bool Builder::EmitInjection() {
    const Sirit::Id f32 = T(Basic::F32);
    const Sirit::Id vec4 = Vec(f32, 4);
    // The block is PushData()'s: SPIR-V has one PushConstant variable per entry point, so the
    // injection's five vec4 (AbiV2::ModPushData) are the members after PushData's eight. Its
    // offsets start at AbiV2::ModPushOffset, which PushData() decorates.
    constexpr u32 FirstModMember = 8;
    const Sirit::Id push = PushData();
    const auto load_param = [&](u32 index) {
        const Sirit::Id ptr = module_.OpAccessChain(
            Ptr(spv::StorageClass::PushConstant, vec4), push, ConstU32(FirstModMember + index));
        return module_.OpLoad(vec4, ptr);
    };

    // `vertex_pos`: xyz of the fetch attribute with the lowest input location that converts to
    // float (the engine-conventional POSITION stream), read through the program's own VGPR path
    // so the fetch shader's DST_SEL swizzle and number conversion apply. Without draw state
    // (a synthetic module) it is attribute 0, like the generic input form. The unmatched case,
    // a program with no float attribute, is the zero vector rather than a miscompile.
    const auto vertex_position = [&]() {
        const Sirit::Id f32_type = T(Basic::F32);
        u32 base_vgpr = 0;
        if (vertex_ != nullptr) {
            const VertexInputAttribute* chosen = nullptr;
            for (const auto& attribute : vertex_->attributes) {
                const auto number_class = Gcn::GetNumberClass(attribute.number_format);
                if (number_class == Gcn::NumberClass::Sint ||
                    number_class == Gcn::NumberClass::Uint) {
                    continue;
                }
                if (chosen == nullptr || attribute.location < chosen->location) {
                    chosen = &attribute;
                }
            }
            if (chosen == nullptr) {
                const Sirit::Id zero = ConstF32(0.0f);
                return module_.OpCompositeConstruct(Vec(f32_type, 3),
                                                    std::vector<Sirit::Id>(3, zero));
            }
            base_vgpr = chosen->dest_vgpr;
        }
        std::vector<Sirit::Id> parts;
        for (u32 component = 0; component < 3; ++component) {
            parts.push_back(module_.OpBitcast(f32_type, VertexInputValue(base_vgpr + component)));
        }
        return module_.OpCompositeConstruct(Vec(f32_type, 3), parts);
    };

    Sirit::Id clip = module_.OpLoad(vec4, PositionOutput());
    std::vector<InjectValue> locals;
    for (const auto& statement : injection_->statements) {
        if (statement.local >= locals.size()) {
            locals.resize(statement.local + 1, InjectValue{});
        }
    }

    const auto type_of = [&](Inject::Type type) {
        switch (type) {
        case Inject::Type::Float:
            return f32;
        case Inject::Type::Vec2:
            return Vec(f32, 2);
        case Inject::Type::Vec3:
            return Vec(f32, 3);
        case Inject::Type::Vec4:
            return Vec(f32, 4);
        }
        return f32;
    };
    const auto broadcast = [&](const InjectValue& value, Inject::Type type) -> InjectValue {
        if (value.type == type) {
            return value;
        }
        const u32 count = Inject::Components(type);
        return InjectValue{module_.OpCompositeConstruct(type_of(type),
                                                  std::vector<Sirit::Id>(count, value.id)),
                     type};
    };
    const auto components = [&](InjectValue value, std::vector<Sirit::Id>& out) {
        const u32 count = Inject::Components(value.type);
        if (count == 1) {
            out.push_back(value.id);
            return;
        }
        for (u32 i = 0; i < count; ++i) {
            out.push_back(module_.OpCompositeExtract(f32, value.id, i));
        }
    };
    const auto make_vector = [&](Inject::Type type, const std::vector<Sirit::Id>& parts) -> InjectValue {
        if (parts.size() == 1 && Inject::Components(type) == 1) {
            return InjectValue{parts[0], type};
        }
        return InjectValue{module_.OpCompositeConstruct(type_of(type), parts), type};
    };
    const auto binary = [&](Inject::ExprOp op, const InjectValue& left, const InjectValue& right,
                            Inject::Type type) -> InjectValue {
        const InjectValue a = broadcast(left, type);
        const InjectValue b = broadcast(right, type);
        const Sirit::Id result_type = type_of(type);
        Sirit::Id id{};
        switch (op) {
        case Inject::ExprOp::Add:
            id = module_.OpFAdd(result_type, a.id, b.id);
            break;
        case Inject::ExprOp::Sub:
            id = module_.OpFSub(result_type, a.id, b.id);
            break;
        case Inject::ExprOp::Mul:
            id = module_.OpFMul(result_type, a.id, b.id);
            break;
        case Inject::ExprOp::Div:
            id = module_.OpFDiv(result_type, a.id, b.id);
            break;
        default:
            return InjectValue{};
        }
        return InjectValue{id, type};
    };
    const auto glsl = [&](u32 instruction, Inject::Type type, Sirit::Id argument) {
        return module_.OpExtInst(type_of(type), module_.GetGLSLstd450(), instruction, argument);
    };

    std::function<InjectValue(const Inject::Expr&)> emit;
    emit = [&](const Inject::Expr& expr) -> InjectValue {
        const auto type = expr.type;
        switch (expr.op) {
        case Inject::ExprOp::Constant:
            if (type == Inject::Type::Float) {
                return InjectValue{ConstF32(expr.value), type};
            } else {
                const Sirit::Id component = ConstF32(expr.value);
                return InjectValue{module_.OpCompositeConstruct(
                                 type_of(type),
                                 std::vector<Sirit::Id>(Inject::Components(type), component)),
                             type};
            }
        case Inject::ExprOp::Clip:
            return InjectValue{clip, Inject::Type::Vec4};
        case Inject::ExprOp::VertexPos:
            return InjectValue{vertex_position(), Inject::Type::Vec3};
        case Inject::ExprOp::Param:
            return InjectValue{load_param(expr.param), Inject::Type::Vec4};
        case Inject::ExprOp::Time: {
            const Sirit::Id clock_ptr = module_.OpAccessChain(
                Ptr(spv::StorageClass::PushConstant, vec4), push,
                ConstU32(FirstModMember + Shader::AbiV2::ModParamVectors));
            const Sirit::Id clock = module_.OpLoad(vec4, clock_ptr);
            return InjectValue{module_.OpCompositeExtract(f32, clock, 0), Inject::Type::Float};
        }
        case Inject::ExprOp::Local: {
            if (expr.local >= locals.size() || locals[expr.local].id.value == 0) {
                Fail("inject_local", std::to_string(expr.local));
                return InjectValue{};
            }
            return locals[expr.local];
        }
        case Inject::ExprOp::Swizzle: {
            InjectValue base = emit(expr.args[0]);
            if (expr.swizzle_size == 4 && expr.swizzle[0] == 0 && expr.swizzle[1] == 1 &&
                expr.swizzle[2] == 2 && expr.swizzle[3] == 3) {
                return base;
            }
            if (expr.swizzle_size == 1) {
                return InjectValue{module_.OpCompositeExtract(f32, base.id, expr.swizzle[0]),
                             Inject::Type::Float};
            }
            std::array<Sirit::Literal, 4> indices{};
            for (u8 i = 0; i < expr.swizzle_size; ++i) {
                indices[i] = expr.swizzle[i];
            }
            return InjectValue{module_.OpVectorShuffle(
                             type_of(type), base.id, base.id,
                             std::span<const Sirit::Literal>{indices.data(), expr.swizzle_size}),
                         type};
        }
        case Inject::ExprOp::Neg: {
            InjectValue value = emit(expr.args[0]);
            return InjectValue{module_.OpFNegate(type_of(value.type), value.id), value.type};
        }
        case Inject::ExprOp::Add:
        case Inject::ExprOp::Sub:
        case Inject::ExprOp::Mul:
        case Inject::ExprOp::Div:
            return binary(expr.op, emit(expr.args[0]), emit(expr.args[1]), type);
        case Inject::ExprOp::Construct: {
            std::vector<Sirit::Id> parts;
            for (const auto& argument : expr.args) {
                InjectValue value = emit(argument);
                if (value.id.value == 0) {
                    return value;
                }
                components(value, parts);
            }
            if (parts.size() == 1 && Inject::Components(type) == 1) {
                return InjectValue{parts[0], type};
            }
            return InjectValue{module_.OpCompositeConstruct(type_of(type), parts), type};
        }
        case Inject::ExprOp::Call: {
            std::vector<InjectValue> args;
            for (const auto& argument : expr.args) {
                args.push_back(emit(argument));
                if (args.back().id.value == 0) {
                    return args.back();
                }
            }
            switch (expr.call) {
            case Inject::Call::Sin:
                return InjectValue{glsl(GLSLstd450Sin, type, args[0].id), type};
            case Inject::Call::Cos:
                return InjectValue{glsl(GLSLstd450Cos, type, args[0].id), type};
            case Inject::Call::Abs:
                return InjectValue{module_.OpFAbs(type_of(type), args[0].id), type};
            case Inject::Call::Sqrt:
                return InjectValue{module_.OpSqrt(type_of(type), args[0].id), type};
            case Inject::Call::Floor:
                return InjectValue{module_.OpFloor(type_of(type), args[0].id), type};
            case Inject::Call::Fract:
                return InjectValue{module_.OpFract(type_of(type), args[0].id), type};
            case Inject::Call::Dot:
                return InjectValue{module_.OpDot(T(Basic::F32), args[0].id, args[1].id),
                             Inject::Type::Float};
            case Inject::Call::Length:
                return InjectValue{glsl(GLSLstd450Length, Inject::Type::Float, args[0].id),
                             Inject::Type::Float};
            case Inject::Call::Normalize:
                return InjectValue{glsl(GLSLstd450Normalize, type, args[0].id), type};
            case Inject::Call::Min:
                return InjectValue{module_.OpFMin(type_of(type), args[0].id, args[1].id), type};
            case Inject::Call::Max:
                return InjectValue{module_.OpFMax(type_of(type), args[0].id, args[1].id), type};
            case Inject::Call::Mix: {
                const InjectValue t = broadcast(args[2], type);
                const InjectValue difference = binary(Inject::ExprOp::Sub, args[1], args[0], type);
                const InjectValue scaled = binary(Inject::ExprOp::Mul, difference, t, type);
                return binary(Inject::ExprOp::Add, args[0], scaled, type);
            }
            case Inject::Call::Clamp: {
                const InjectValue a = broadcast(args[0], type);
                const InjectValue low = broadcast(args[1], type);
                const InjectValue high = broadcast(args[2], type);
                const InjectValue clamped{
                    module_.OpFMax(type_of(type), a.id, low.id), type};
                return InjectValue{module_.OpFMin(type_of(type), clamped.id, high.id), type};
            }
            }
            return InjectValue{};
        }
        }
        return InjectValue{};
    };

    const auto current = [&](const Inject::Statement& statement) -> InjectValue {
        if (statement.clip_target) {
            return InjectValue{clip, Inject::Type::Vec4};
        }
        if (statement.local >= locals.size()) {
            Fail("inject_local", std::to_string(statement.local));
            return InjectValue{};
        }
        return locals[statement.local];
    };

    for (const auto& statement : injection_->statements) {
        InjectValue value = emit(statement.value);
        if (value.id.value == 0) {
            return false;
        }
        if (statement.kind == Inject::Statement::Kind::Declare) {
            locals[statement.local] = value;
            continue;
        }
        if (statement.compound) {
            InjectValue target = current(statement);
            if (target.id.value == 0) {
                return false;
            }
            if (statement.has_swizzle) {
                const InjectValue whole = target;
                std::vector<Sirit::Id> parts;
                components(whole, parts);
                std::vector<Sirit::Id> sub;
                for (u8 i = 0; i < statement.swizzle_size; ++i) {
                    sub.push_back(parts[statement.swizzle[i]]);
                }
                const Inject::Type sub_type = statement.swizzle_size == 1
                                                  ? Inject::Type::Float
                                                  : Inject::Type(statement.swizzle_size == 2
                                                                     ? Inject::Type::Vec2
                                                                 : statement.swizzle_size == 3
                                                                     ? Inject::Type::Vec3
                                                                     : Inject::Type::Vec4);
                target = make_vector(sub_type, sub);
            }
            value = binary(statement.assign_op, target, value, statement.type);
            if (value.id.value == 0) {
                return false;
            }
        }
        if (!statement.has_swizzle) {
            if (statement.clip_target) {
                clip = value.id;
            } else {
                locals[statement.local] = value;
            }
            continue;
        }
        InjectValue base = current(statement);
        if (base.id.value == 0) {
            return false;
        }
        std::vector<Sirit::Id> parts;
        components(base, parts);
        std::vector<Sirit::Id> inserted;
        components(value, inserted);
        if (inserted.size() != statement.swizzle_size) {
            return Fail("inject_swizzle", "value and target sizes differ");
        }
        for (u8 i = 0; i < statement.swizzle_size; ++i) {
            parts[statement.swizzle[i]] = inserted[i];
        }
        const InjectValue whole = make_vector(base.type, parts);
        if (statement.clip_target) {
            clip = whole.id;
        } else {
            locals[statement.local] = whole;
        }
    }
    module_.OpStore(PositionOutput(), clip);
    return true;
}

} // namespace GcnV2::Spirv
