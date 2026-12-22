// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the whole translation chain (decode, CFG, structure, IR, plan, SPIR-V) as
// one call. The shadow mode and the runtime adapter must run exactly the same steps, otherwise a
// program the shadow validated is not the program the game would bind.
#pragma once

#include <memory>
#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/motion_plan.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/plan/upscale_hints.h"
#include "shader/v2/plan/wave32.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2 {

namespace Inject {
struct Program;
}

/// Stage- and specialization-independent front-end output of one guest GCN program:
/// decode, CFG, dominator tree, structured control-flow tree, SSA IR, and resource plan.
struct FrontEnd {
    bool ok = false;
    std::string reason;
    std::string detail;
    std::vector<u32> code;
    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    Plan::Plan plan;
    bool has_fetch_shader = false;
    u32 fetch_sgpr_base = 0;
};

struct FrontEndCacheStats {
    u64 hits = 0;
    u64 misses = 0;
    size_t entries = 0;
};

/// True when BB_V2_FRONTEND_CACHE is enabled (default 1; =0 disables caching).
[[nodiscard]] bool FrontEndCacheEnabled();

/// Acquires the FrontEnd for `code` (from the bounded thread-safe cache when enabled, or freshly
/// built when BB_V2_FRONTEND_CACHE=0).
[[nodiscard]] std::shared_ptr<const FrontEnd> AcquireFrontEnd(std::span<const u32> code);

/// Current hit/miss counters and live entry count of the FrontEnd cache.
[[nodiscard]] FrontEndCacheStats GetFrontEndCacheStats();

/// Clears all entries and resets the hit/miss counters of the FrontEnd cache.
void ResetFrontEndCache();

struct TranslateOptions {
    const Spirv::VertexExportMap* exports = nullptr;
    u32 subgroup_size = 0;
    const Spirv::ComputeInfo* compute = nullptr;
    u32 user_data_binding = 65535;
    const Plan::BufferFormatFetcher* formats = nullptr;
    const Spirv::GeometryInfo* geometry = nullptr;
    const Spirv::VertexStageInfo* vertex = nullptr;
    const Spirv::FragmentStageInfo* fragment = nullptr;
    u32 user_data_mask = 0;
    bool user_data_vertex = false;
    bool buffer_offsets = true;
    const Spirv::FloatModes* float_modes = nullptr;
    const Inject::Program* injection = nullptr;
    bool bindless = false;
    bool table = false;
    bool table_draw_id = false;
    const Spirv::TessellationInfo* tess = nullptr;
    u64 program_hash = 0;
    bool table_writable = false;
    bool table_fmt_null = false;
    const Spirv::ReadyInfo* ready = nullptr;
};

struct Translation {
    bool ok = false;
    std::string reason; ///< the first refusing step or Spirv::Error::reason
    std::string detail;
    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    Plan::Plan plan;
    /// The camera/palette/instance reads of the POS0 path (plan/motion_plan.h). Module
    /// metadata: the renderer's universal camera and instance history read it.
    Plan::MotionPlan motion;
    std::vector<u32> spirv; ///< written only when ok
    /// BB_V2_BINDLESS: the module reads the set-1 arrays; the plan's descriptors of those kinds
    /// are not individual bindings and the caller puts their per-draw indices into the push block.
    bool bindless = false;
    /// BB_V2_TABLE: the module reads PushData and its V# buffers from the per-draw row (set 2);
    /// the push constant is only the row index.
    bool table = false;
    /// BB_V2_TABLE_DRAW_ID: the pushed word is the first row of a series and the vertex module
    /// adds gl_DrawID; the fragment module reads the row from a flat varying.
    bool table_draw_id = false;
    /// The module reads a user-data word outside its packed SGPR slots (Spirv::Error); only then
    /// does a draw bind a flat user-data record for the stage.
    bool uses_flat_ud = false;
    /// What the program says about its role in a frame (stage Vertex and Fragment only); read by
    /// the temporal upscaler and the smart mip bias. Set whether or not SPIR-V generation succeeds.
    Plan::UpscaleHints upscale;
    /// True when the program or its plan uses any 64-lane wave feature (ballots, EXEC/VCC masks,
    /// cross-lane ops, swizzles, GDS, state-machine fallback or compute shared/barriers); false
    /// when it is safe to run in Wave32 (BB_V2_AUTO_WAVE32).
    bool requires_wave64 = true;
};

/// The plan-producing half of Translate: decode, CFG, IR and BuildPlan, without SPIR-V. The
/// stage adapter runs it first because the plan names the program's image slots: each slot's T#
/// (the draw's user data) decides the image type the module must declare, and that type is stage
/// info the caller has to supply to Translate itself. Returns false with `reason`/`detail` on the
/// same refusals Translate would report.
[[nodiscard]] bool BuildProgramPlan(std::span<const u32> code, Plan::Plan& plan,
                                    std::string& reason, std::string& detail,
                                    Spirv::Stage stage = Spirv::Stage::Fragment,
                                    bool* requires_wave64 = nullptr);

/// Runs the v2 chain on one guest program. `exports` is the draw's POS1..3 map (nullptr keeps the
/// explicit export_target refusal); `compute` is required for Stage::Compute; `geometry` is the
/// geometry stage's draw state (topology, output count, copy shader map) and is required for
/// Stage::Geometry.
///
/// `formats` resolves the V# format of every formatted buffer (BUFFER_*_FORMAT_*) from the
/// draw's user data. The format is part of the module: the caller must keep all resolved
/// `Translation::plan.resources[i].format` values in its pipeline key, and recompiling with a
/// different V# format is required. Without a fetcher such a program is refused with
/// buffer_form, never compiled with a guessed format.
///
/// `program_hash` (non-zero) is written into the module's OpSource as the stable program name
/// `GCN_<stage>_<16 hex>`; it names a mod target independently of the module revision.
[[nodiscard]] Translation Translate(const FrontEnd& fe, Spirv::Stage stage,
                                    const TranslateOptions& options);

[[nodiscard]] Translation Translate(std::span<const u32> code, Spirv::Stage stage,
                                    const TranslateOptions& options);

[[nodiscard]] inline Translation
Translate(std::span<const u32> code, Spirv::Stage stage,
          const Spirv::VertexExportMap* exports = nullptr, u32 subgroup_size = 0,
          const Spirv::ComputeInfo* compute = nullptr, u32 user_data_binding = 65535,
          const Plan::BufferFormatFetcher* formats = nullptr,
          const Spirv::GeometryInfo* geometry = nullptr,
          const Spirv::VertexStageInfo* vertex = nullptr,
          const Spirv::FragmentStageInfo* fragment = nullptr, u32 user_data_mask = 0,
          bool user_data_vertex = false, bool buffer_offsets = true,
          const Spirv::FloatModes* float_modes = nullptr,
          const Inject::Program* injection = nullptr, bool bindless = false, bool table = false,
          bool table_draw_id = false, const Spirv::TessellationInfo* tess = nullptr,
          u64 program_hash = 0, bool table_writable = false, bool table_fmt_null = false,
          const Spirv::ReadyInfo* ready = nullptr) {
    TranslateOptions options{};
    options.exports = exports;
    options.subgroup_size = subgroup_size;
    options.compute = compute;
    options.user_data_binding = user_data_binding;
    options.formats = formats;
    options.geometry = geometry;
    options.vertex = vertex;
    options.fragment = fragment;
    options.user_data_mask = user_data_mask;
    options.user_data_vertex = user_data_vertex;
    options.buffer_offsets = buffer_offsets;
    options.float_modes = float_modes;
    options.injection = injection;
    options.bindless = bindless;
    options.table = table;
    options.table_draw_id = table_draw_id;
    options.tess = tess;
    options.program_hash = program_hash;
    options.table_writable = table_writable;
    options.table_fmt_null = table_fmt_null;
    options.ready = ready;
    return Translate(code, stage, options);
}

} // namespace GcnV2
