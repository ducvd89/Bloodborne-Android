// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: upstream's Gcn format names on this tree's AmdGpu types (gpu/shader/v2 stays an
// unmodified copy of upstream).
#pragma once

#include "video_core/amdgpu/pixel_format.h"
#include "video_core/amdgpu/regs_shader.h"

namespace Gcn {
using AmdGpu::CompMapping;
using AmdGpu::CompSwizzle;
using AmdGpu::DataFormat;
using AmdGpu::GetNumberClass;
using AmdGpu::IdentityMapping;
using AmdGpu::MapNumberConversion;
using AmdGpu::NumberClass;
using AmdGpu::NumberConversion;
using AmdGpu::NumberFormat;
using AmdGpu::RemapDataFormat;
using AmdGpu::RemapNumberFormat;
using AmdGpu::RemapSwizzle;
using AmdGpu::ShaderExportFormat;
} // namespace Gcn
