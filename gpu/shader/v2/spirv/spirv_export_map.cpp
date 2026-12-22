// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the POS1..POS3 output map as the draw's PA_CL_VS_OUT_CNTL lays it out.
// The v2 translator is not connected to the draw yet, so this is the same map MapOutputs
// (render/pipeline_key.cpp) builds for the old frontend, without the Shader::Output spellings
// the v2 emitter does not use.
#include "shader/v2/spirv/spirv.h"

#include "gcn/regs_raster.h"

namespace GcnV2::Spirv {

VertexExportMap VertexExportMapFromControl(const Gcn::VsOutputControl& control) noexcept {
    VertexExportMap map;
    u32 position = 0;
    if (control.vs_out_misc_enable) {
        auto& misc = map.position[position++];
        if (control.use_vtx_point_size) {
            misc[0] = {ExportOutput::PointSize, 0};
        }
        // Components 1 and 2 carry the edge/cut and kill flags, which have no Vulkan output;
        // the render target index shares component 2 with the kill flag (MapOutputs).
        if (!control.use_vtx_kill_flag && control.use_vtx_render_target_idx) {
            misc[2] = {ExportOutput::Layer, 0};
        }
        if (control.use_vtx_viewport_idx) {
            misc[3] = {ExportOutput::ViewportIndex, 0};
        }
    }
    const std::array<bool, 2> distance_vectors = {bool(control.vs_out_ccdist0_enable),
                                                  bool(control.vs_out_ccdist1_enable)};
    for (u32 vector = 0; vector < distance_vectors.size(); ++vector) {
        if (!distance_vectors[vector]) {
            continue;
        }
        auto& outputs = map.position[position++];
        for (u32 component = 0; component < outputs.size(); ++component) {
            const u32 index = vector * 4 + component;
            if (control.IsClipDistEnabled(index)) {
                outputs[component] = {ExportOutput::ClipDistance, u8(index)};
            } else if (control.IsCullDistEnabled(index)) {
                outputs[component] = {ExportOutput::CullDistance, u8(index)};
            }
        }
    }
    return map;
}

VertexExportMap DefaultVertexExportMap() noexcept {
    Gcn::VsOutputControl control{};
    control.vs_out_misc_enable = 1;
    control.use_vtx_point_size = 1;
    return VertexExportMapFromControl(control);
}

} // namespace GcnV2::Spirv
