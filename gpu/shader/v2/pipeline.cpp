// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#include "shader/v2/pipeline.h"

#include <chrono>

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/decode/decode.h"
#include "shader/v2/ir/build.h"

namespace GcnV2 {

namespace {
std::string Trim(std::string message, size_t limit = 120) {
    if (message.size() > limit) {
        message.resize(limit);
    }
    return message;
}
} // namespace

Translation Translate(std::span<const u32> code, Spirv::Stage stage,
                      const Spirv::VertexExportMap* exports, u32 subgroup_size,
                      const Spirv::ComputeInfo* compute, u32 user_data_binding,
                      const Plan::BufferFormatFetcher* formats,
                      const Spirv::GeometryInfo* geometry,
                      const Spirv::VertexStageInfo* vertex,
                      const Spirv::FragmentStageInfo* fragment, u32 user_data_mask,
                      bool user_data_vertex, bool buffer_offsets) {
    Translation out;
    const auto bytes =
        std::span<const u8>{reinterpret_cast<const u8*>(code.data()), code.size() * sizeof(u32)};
    std::vector<Inst> insts;
    DecodeError decode_error;
    if (!DecodeProgram(bytes, insts, &decode_error)) {
        out.reason = "decode";
        out.detail = Trim(decode_error.message);
        return out;
    }
    Cfg::BuildError cfg_error;
    if (!Cfg::Build(insts, out.cfg, &cfg_error)) {
        out.reason = "cfg";
        out.detail = Trim(cfg_error.message);
        return out;
    }
    Cfg::AnalyzeExec(insts, out.cfg);
    Cfg::DomError dom_error;
    if (!Cfg::ComputeDominators(out.cfg, out.dominators, &dom_error)) {
        out.reason = "dominators";
        out.detail = Trim(dom_error.message);
        return out;
    }
    Cfg::LoopInfo loops;
    Cfg::LoopError loop_error;
    if (!Cfg::FindLoops(out.cfg, out.dominators, loops, &loop_error)) {
        out.reason = "loops";
        out.detail = Trim(loop_error.message);
        return out;
    }
    Cfg::StructureError structure_error;
    if (!Cfg::Structure(out.cfg, out.dominators, loops, out.tree, &structure_error)) {
        out.reason = "structure";
        out.detail = Trim(structure_error.message);
        return out;
    }
    Ir::BuildError ir_error;
    if (!Ir::BuildIr(insts, out.cfg, out.dominators, out.tree, out.ir, &ir_error)) {
        out.reason = "ir";
        out.detail = Trim(ir_error.message);
        return out;
    }
    out.plan = Plan::BuildPlan(out.ir);
    if (formats != nullptr) {
        std::string format_error;
        if (!Plan::ResolveBufferFormats(out.plan, *formats, &format_error)) {
            out.reason = "buffer_form";
            out.detail = Trim(format_error);
            return out;
        }
    }
    Spirv::Error error;
    if (!Spirv::Generate(out.ir, out.cfg, out.dominators, out.tree, out.plan, stage, out.spirv,
                         &error, exports, subgroup_size, compute, geometry, nullptr,
                         user_data_binding, vertex, fragment, user_data_mask, user_data_vertex,
                         buffer_offsets)) {
        out.reason = error.reason.empty() ? "unknown" : error.reason;
        out.detail = Trim(error.detail);
        return out;
    }
    out.ok = true;
    return out;
}

} // namespace GcnV2
