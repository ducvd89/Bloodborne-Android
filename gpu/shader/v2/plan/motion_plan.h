// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the motion plan of a vertex program. A backward walk from the POS0
// export classifies the static buffer/table reads that build the clip position: the camera
// matrix (a 4x4 view-projection, or a 3x4 view with a projection block), the bone palette a
// vertex attribute indexes, and the per-instance world matrix an InstanceIndex indexes. The
// plan is module metadata (like the descriptor plan): the renderer reads the camera from the
// V# another game binds and binds instance history by the hashed world matrix, without the
// 864-byte Bloodborne constant buffer. It is built from the IR and the resource plan only; no
// draw state is read.
#pragma once

#include "shader/v2/plan/plan.h"

namespace GcnV2::Plan {

enum class CameraLayout : u8 {
    None,
    /// camera_slot/camera_offset hold a 3x4 world-to-view matrix; projection_slot/
    /// projection_offset hold the 4x4 D3D projection (elements 0, 5, 10, 11 are its scales).
    View3x4Projection4x4,
    /// camera_slot/camera_offset hold a 4x4 world-to-clip matrix.
    ViewProjection4x4,
};

const char* CameraLayoutName(CameraLayout layout) noexcept;

struct MotionPlan {
    CameraLayout camera_layout = CameraLayout::None;
    u32 camera_slot = NoSlot;      ///< plan resource slot of the camera buffer
    u32 camera_offset = 0;         ///< byte offset of the matrix in that buffer/table
    u32 projection_slot = NoSlot;  ///< plan resource slot of the projection block
    u32 projection_offset = 0;     ///< byte offset of the 4x4 projection

    bool has_bone_palette = false;
    u32 bone_slot = NoSlot;
    u32 bone_offset = 0;  ///< byte offset of the first matrix of a palette load
    u32 bone_stride = 0;  ///< 48/64 when the plan or the index expression shows it, else 0 (the V#'s stride)

    bool has_instance_matrix = false;
    u32 instance_slot = NoSlot;
    u32 instance_offset = 0;
    u32 instance_stride = 0; ///< 48/64 when known, 0 at run time (read from the V#)
    bool instance_4x4 = false;

    /// A reachable read outside the matrices above (wind/wave/time uniforms) moves the vertex
    /// relative to the world matrix. Conservative: an unclassified read or opaque ALU node on
    /// the POS0 path sets it, because a false positive only keeps per-instance history.
    bool has_procedural_vertex_offset = false;

    [[nodiscard]] bool Valid() const noexcept {
        return camera_layout != CameraLayout::None && camera_slot != NoSlot;
    }
};

/// The motion plan of one vertex program. Empty (Valid() == false) for a program whose POS0
/// path does not expose a recognizable camera; the caller keeps the old motion path then.
[[nodiscard]] MotionPlan AnalyzeMotionPlan(const Ir::Program& program, const Plan& plan);

} // namespace GcnV2::Plan
