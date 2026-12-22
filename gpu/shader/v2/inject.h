// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bine shader injections: a mod adds code to the end of one vertex program. The format is a
// small GLSL-like expression language (docs/MODDING.md) whose only inputs are the final clip
// position, the model-space vertex position (`vertex_pos`), the mod's vec4 x4 (`params`, alias
// `mod_params`) and a seconds clock; the output is the new clip position. The translator emits
// it into the v2 module, so injections exist only under BB_SHADER_V2=on.
#pragma once

#include <array>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace GcnV2::Inject {

enum class Type : u8 { Float, Vec2, Vec3, Vec4 };

[[nodiscard]] constexpr u32 Components(Type type) noexcept {
    return type == Type::Float ? 1u : type == Type::Vec2 ? 2u : type == Type::Vec3 ? 3u : 4u;
}

enum class ExprOp : u8 {
    Constant,
    Clip,  ///< the final clip-space position the module wrote
    VertexPos, ///< vec3: the first fetch attribute's xyz (model space, before the program's matrices)
    Param, ///< params[param]: one mod vec4
    Time,  ///< seconds since the port started
    Local,
    Swizzle,
    Neg,
    Add,
    Sub,
    Mul,
    Div,
    Call,
    Construct,
};

enum class Call : u8 { Sin, Cos, Abs, Sqrt, Floor, Fract, Dot, Length, Normalize, Mix, Min, Max, Clamp };

struct Expr {
    ExprOp op = ExprOp::Constant;
    Type type = Type::Float;
    float value = 0.0f;                 ///< Constant
    u32 local = 0;                      ///< Local
    u32 param = 0;                      ///< Param
    Call call = Call::Sin;              ///< Call
    std::array<u8, 4> swizzle{};        ///< Swizzle
    u8 swizzle_size = 0;
    std::vector<Expr> args;
};

struct Statement {
    enum class Kind : u8 { Declare, Assign };
    Kind kind = Kind::Declare;
    Type type = Type::Float;      ///< Declare: the local's type
    u32 local = 0;                ///< Declare/Assign: local slot
    bool clip_target = false;     ///< Assign: the target is `clip`, not a local
    bool has_swizzle = false;     ///< Assign: `clip.xy = ...`
    std::array<u8, 4> swizzle{};
    u8 swizzle_size = 0;
    bool compound = false;             ///< Assign: += -= *= /=
    ExprOp assign_op = ExprOp::Add;
    Expr value;
};

struct Program {
    bool present = false;
    bool valid = false;
    u64 hash = 0; ///< source, params and the DSL ABI version: the module/pipeline key part
    std::string path;
    std::string error;
    std::array<float, 16> params{};
    std::vector<Statement> statements;
};

/// Parses one injection source. `program.hash` is set even when the source is invalid (the
/// caller then keeps the program un-injected, and a fixed file starts a new key).
[[nodiscard]] bool Parse(std::string_view source, std::array<float, 16> params, Program& program,
                         std::string& error);

/// Reads `[shader_inject] params = [...]` from a mod.toml; missing numbers stay zero.
[[nodiscard]] bool ReadParams(std::string_view manifest, std::array<float, 16>& params);

/// BB_SHADER_V2=on (not =off): injections are only emitted by the real v2 path.
[[nodiscard]] bool Active();

/// The injection of a vertex program hash, or null. Scans the enabled mods on the first call.
[[nodiscard]] const Program* Find(u64 pgm_hash);

/// True while no injection is loaded: the per-draw hot-reload check is skipped.
[[nodiscard]] bool Empty();

/// Bumped when a loaded program is replaced or dropped; the remembered pipeline selection
/// drops its slots on a change so an edited file does not stay behind a remembered pipeline.
[[nodiscard]] u64 Generation();

/// Re-reads the injection files (throttled); a changed file gets a new hash, so the next
/// translation of its program makes a new module and pipeline.
void Poll();

/// The stage-state part an injected module adds to the key; `state` unchanged without one.
[[nodiscard]] u64 StageState(const Program* program, u64 state);

/// Seconds since the port started (the DSL's `time`).
[[nodiscard]] float Seconds();

/// Inputs of one vertex for the CPU reference evaluator.
struct EvalInput {
    std::array<float, 4> clip{};
    std::array<float, 3> vertex_pos{};
    std::array<float, 16> params{};
    float time = 0.0f;
};

/// Runs a valid program on the CPU with the semantics the SPIR-V emitter implements, so a mod
/// author (and the tests) can check a displacement without a GPU. False for an invalid program.
[[nodiscard]] bool Evaluate(const Program& program, const EvalInput& input,
                            std::array<float, 4>& clip);

/// Live parameter overrides: a host module can feed a vec4 to `params[index]` every frame (the
/// player position and a trample radius, for example) without touching the mod's manifest. They
/// change push constants only, never the program, so no pipeline is rebuilt.
void SetLiveParam(u32 index, const std::array<float, 4>& value);
void ClearLiveParams();
/// Applies the overrides to a draw's params; one relaxed load when none is set.
void ApplyLiveParams(std::array<float, 16>& params);

/// Logs once per program that its injection is not used because the v2 path is off; hash 0
/// logs once whether any injection is loaded at all (the callers' first-draw notice).
void ReportUnsupported(u64 pgm_hash);

} // namespace GcnV2::Inject
