// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bine shader injections: a CPU reference of the DSL (the SPIR-V emitter's twin) and the live
// parameter overrides a host module feeds each frame. The evaluator exists so a displacement
// (a sway, a trample) can be checked without a GPU; it must follow spirv_inject.cpp's rules.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <vector>

#include "shader/v2/inject.h"

namespace GcnV2::Inject {

namespace {

struct Value {
    std::array<float, 4> c{};
    Type type = Type::Float;
};

Value Broadcast(const Value& value, Type type) {
    if (value.type == type) {
        return value;
    }
    Value out;
    out.type = type;
    out.c.fill(value.c[0]);
    return out;
}

Value Binary(ExprOp op, const Value& left, const Value& right, Type type) {
    const Value a = Broadcast(left, type);
    const Value b = Broadcast(right, type);
    Value out;
    out.type = type;
    for (u32 i = 0; i < Components(type); ++i) {
        switch (op) {
        case ExprOp::Add:
            out.c[i] = a.c[i] + b.c[i];
            break;
        case ExprOp::Sub:
            out.c[i] = a.c[i] - b.c[i];
            break;
        case ExprOp::Mul:
            out.c[i] = a.c[i] * b.c[i];
            break;
        default:
            out.c[i] = a.c[i] / b.c[i];
            break;
        }
    }
    return out;
}

struct Evaluator {
    const EvalInput& in;
    std::array<float, 4> clip;
    std::vector<Value> locals;

    Value Map(const Value& value, float (*fn)(float)) const {
        Value out = value;
        for (u32 i = 0; i < Components(value.type); ++i) {
            out.c[i] = fn(value.c[i]);
        }
        return out;
    }

    Value Eval(const Expr& expr) {
        switch (expr.op) {
        case ExprOp::Constant: {
            Value out;
            out.type = expr.type;
            out.c.fill(expr.value);
            return out;
        }
        case ExprOp::Clip:
            return {clip, Type::Vec4};
        case ExprOp::VertexPos:
            return {{in.vertex_pos[0], in.vertex_pos[1], in.vertex_pos[2], 0.0f}, Type::Vec3};
        case ExprOp::Param: {
            Value out;
            out.type = Type::Vec4;
            for (u32 i = 0; i < 4; ++i) {
                out.c[i] = in.params[expr.param * 4 + i];
            }
            return out;
        }
        case ExprOp::Time: {
            Value out;
            out.c[0] = in.time;
            return out;
        }
        case ExprOp::Local:
            return expr.local < locals.size() ? locals[expr.local] : Value{};
        case ExprOp::Swizzle: {
            const Value base = Eval(expr.args[0]);
            Value out;
            out.type = expr.type;
            for (u8 i = 0; i < expr.swizzle_size; ++i) {
                out.c[i] = base.c[expr.swizzle[i]];
            }
            return out;
        }
        case ExprOp::Neg: {
            Value out = Eval(expr.args[0]);
            for (float& component : out.c) {
                component = -component;
            }
            return out;
        }
        case ExprOp::Add:
        case ExprOp::Sub:
        case ExprOp::Mul:
        case ExprOp::Div:
            return Binary(expr.op, Eval(expr.args[0]), Eval(expr.args[1]), expr.type);
        case ExprOp::Construct: {
            Value out;
            out.type = expr.type;
            u32 at = 0;
            for (const Expr& argument : expr.args) {
                const Value part = Eval(argument);
                for (u32 i = 0; i < Components(part.type) && at < 4; ++i) {
                    out.c[at++] = part.c[i];
                }
            }
            return out;
        }
        case ExprOp::Call:
            return EvalCall(expr);
        }
        return {};
    }

    Value EvalCall(const Expr& expr) {
        std::vector<Value> args;
        for (const Expr& argument : expr.args) {
            args.push_back(Eval(argument));
        }
        const Type type = expr.type;
        const u32 count = Components(args[0].type);
        Value out;
        out.type = type;
        switch (expr.call) {
        case Call::Sin:
            return Map(args[0], [](float x) { return std::sin(x); });
        case Call::Cos:
            return Map(args[0], [](float x) { return std::cos(x); });
        case Call::Abs:
            return Map(args[0], [](float x) { return std::fabs(x); });
        case Call::Sqrt:
            return Map(args[0], [](float x) { return std::sqrt(x); });
        case Call::Floor:
            return Map(args[0], [](float x) { return std::floor(x); });
        case Call::Fract:
            return Map(args[0], [](float x) { return x - std::floor(x); });
        case Call::Dot: {
            float sum = 0.0f;
            for (u32 i = 0; i < count; ++i) {
                sum += args[0].c[i] * args[1].c[i];
            }
            out.c[0] = sum;
            return out;
        }
        case Call::Length:
        case Call::Normalize: {
            float sum = 0.0f;
            for (u32 i = 0; i < count; ++i) {
                sum += args[0].c[i] * args[0].c[i];
            }
            const float length = std::sqrt(sum);
            if (expr.call == Call::Length) {
                out.c[0] = length;
                return out;
            }
            for (u32 i = 0; i < count; ++i) {
                out.c[i] = args[0].c[i] / length;
            }
            return out;
        }
        case Call::Min:
        case Call::Max:
            for (u32 i = 0; i < Components(type); ++i) {
                out.c[i] = expr.call == Call::Min ? std::min(args[0].c[i], args[1].c[i])
                                                  : std::max(args[0].c[i], args[1].c[i]);
            }
            return out;
        case Call::Mix: {
            const Value t = Broadcast(args[2], type);
            for (u32 i = 0; i < Components(type); ++i) {
                out.c[i] = args[0].c[i] + (args[1].c[i] - args[0].c[i]) * t.c[i];
            }
            return out;
        }
        case Call::Clamp: {
            const Value a = Broadcast(args[0], type);
            const Value low = Broadcast(args[1], type);
            const Value high = Broadcast(args[2], type);
            for (u32 i = 0; i < Components(type); ++i) {
                out.c[i] = std::min(std::max(a.c[i], low.c[i]), high.c[i]);
            }
            return out;
        }
        }
        return out;
    }

    void Run(const Statement& statement) {
        Value value = Eval(statement.value);
        if (statement.kind == Statement::Kind::Declare) {
            locals[statement.local] = value;
            return;
        }
        Value whole = statement.clip_target ? Value{clip, Type::Vec4} : locals[statement.local];
        if (statement.compound) {
            Value target = whole;
            if (statement.has_swizzle) {
                target = Value{};
                target.type = statement.type;
                for (u8 i = 0; i < statement.swizzle_size; ++i) {
                    target.c[i] = whole.c[statement.swizzle[i]];
                }
            }
            value = Binary(statement.assign_op, target, value, statement.type);
        }
        if (statement.has_swizzle) {
            for (u8 i = 0; i < statement.swizzle_size; ++i) {
                whole.c[statement.swizzle[i]] = value.c[i];
            }
        } else {
            whole = value;
        }
        if (statement.clip_target) {
            clip = whole.c;
        } else {
            locals[statement.local] = whole;
        }
    }
};

std::array<std::atomic<u32>, 16> live_bits{};
std::atomic<u32> live_mask{0};

} // namespace

bool Evaluate(const Program& program, const EvalInput& input, std::array<float, 4>& clip) {
    if (!program.valid) {
        return false;
    }
    Evaluator evaluator{input, input.clip, {}};
    for (const Statement& statement : program.statements) {
        if (statement.local >= evaluator.locals.size()) {
            evaluator.locals.resize(statement.local + 1);
        }
    }
    for (const Statement& statement : program.statements) {
        evaluator.Run(statement);
    }
    clip = evaluator.clip;
    return true;
}

void SetLiveParam(u32 index, const std::array<float, 4>& value) {
    if (index >= 4) {
        return;
    }
    for (u32 i = 0; i < 4; ++i) {
        live_bits[index * 4 + i].store(std::bit_cast<u32>(value[i]), std::memory_order_relaxed);
    }
    live_mask.fetch_or(1u << index, std::memory_order_release);
}

void ClearLiveParams() {
    live_mask.store(0, std::memory_order_release);
}

void ApplyLiveParams(std::array<float, 16>& params) {
    const u32 mask = live_mask.load(std::memory_order_acquire);
    if (mask == 0) {
        return;
    }
    for (u32 index = 0; index < 4; ++index) {
        if ((mask & (1u << index)) == 0) {
            continue;
        }
        for (u32 i = 0; i < 4; ++i) {
            params[index * 4 + i] =
                std::bit_cast<float>(live_bits[index * 4 + i].load(std::memory_order_relaxed));
        }
    }
}

} // namespace GcnV2::Inject
