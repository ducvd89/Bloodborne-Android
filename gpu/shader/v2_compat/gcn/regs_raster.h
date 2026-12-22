// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: PA_CL_VS_OUT_CNTL.
#pragma once

#include "video_core/amdgpu/regs_primitive.h"

namespace Gcn {
// spirv.h forward-declares Gcn::VsOutputControl, so an alias would not do.
struct VsOutputControl : AmdGpu::VsOutputControl {};
} // namespace Gcn
