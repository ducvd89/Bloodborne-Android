// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: the sampling modifiers an IMAGE_* mnemonic carries.
#pragma once
#include <string_view>

#include "common/types.h"

namespace GcnV2 {

enum class MimgModifier : u32 {
    Lod,
    LodBias,
    LodClamp,
    Derivative,
    CoarseDerivative,
    Level0,
    Pcf,
    Offset,
};

u32 MimgModifiersOf(std::string_view name) noexcept;

} // namespace GcnV2
