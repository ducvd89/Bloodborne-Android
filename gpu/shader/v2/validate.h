// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// SPIRV-Tools validation in the Vulkan 1.1 environment, shared by the shadow mode and the
// runtime adapter. Without SPIRV-Tools the build trusts the generator (BB_HAVE_SPIRV_TOOLS is
// set by CMake when the library is found).
#pragma once

#include <span>
#include <string>

#include "common/types.h"

namespace GcnV2 {

[[nodiscard]] bool ValidateModule(std::span<const u32> words, std::string& message);

} // namespace GcnV2
