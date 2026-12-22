// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// bbport translator v2: the whole translation chain (decode, CFG, structure, IR, plan, SPIR-V) as
// one call. The shadow mode and the runtime adapter must run exactly the same steps, otherwise a
// program the shadow validated is not the program the game would bind.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/exec.h"
#include "shader/v2/cfg/loops.h"
#include "shader/v2/cfg/structure.h"
#include "shader/v2/ir/program.h"
#include "shader/v2/plan/plan.h"
#include "shader/v2/spirv/spirv.h"

namespace GcnV2 {

struct Translation {
    bool ok = false;
    std::string reason; ///< the first refusing step or Spirv::Error::reason
    std::string detail;
    Cfg::Program cfg;
    Cfg::Dominators dominators;
    Cfg::Tree tree;
    Ir::Program ir;
    Plan::Plan plan;
    std::vector<u32> spirv; ///< written only when ok
};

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
[[nodiscard]] Translation Translate(std::span<const u32> code, Spirv::Stage stage,
                                    const Spirv::VertexExportMap* exports = nullptr,
                                    u32 subgroup_size = 0,
                                    const Spirv::ComputeInfo* compute = nullptr,
                                    u32 user_data_binding = 65535,
                                    const Plan::BufferFormatFetcher* formats = nullptr,
                                    const Spirv::GeometryInfo* geometry = nullptr,
                                    const Spirv::VertexStageInfo* vertex = nullptr,
                                    const Spirv::FragmentStageInfo* fragment = nullptr,
                                    u32 user_data_mask = 0, bool user_data_vertex = false,
                                    bool buffer_offsets = true);

} // namespace GcnV2
