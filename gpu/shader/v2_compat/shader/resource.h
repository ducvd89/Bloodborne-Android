// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Translator v2 glue: the recompiler's resource limits and push data.
#pragma once

#include "shader_recompiler/resource.h"

namespace Shader {
/// Upstream's guest window of the BDA page table (its profile.h), for translator v2's paged
/// accesses, which this tree does not ask for.
inline constexpr u64 PageTableBase = 0x800000000ull;
inline constexpr u64 PageTableSpan = u64{1} << 36;
} // namespace Shader
