// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 4: operand helpers shared by the memory emitters. A resource
// descriptor is a group of consecutive scalar registers; the helpers read each dword as an
// ordinary b32 value so the SSA builder keeps the descriptor's provenance.
#pragma once

#include <vector>

#include "shader/v2/ir/emitter.h"

namespace GcnV2::Ir {

/// One scalar register dword (an undefined register reads as the shared Undef value).
u32 ReadSgprDword(Emitter& emitter, u32 code);

/// A 64-bit scalar pair, assembled as Make64(lo, hi).
u32 ReadSgprPair(Emitter& emitter, u32 code);

/// One vector register dword.
u32 ReadVgprDword(Emitter& emitter, u32 code);

/// Appends `count` consecutive SGPR dwords starting at `base`.
void AppendSgprDwords(Emitter& emitter, std::vector<u32>& args, u32 base, u32 count);

} // namespace GcnV2::Ir
