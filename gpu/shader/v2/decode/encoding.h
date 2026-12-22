// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

/// The encoding of the instruction starting with `token` (Illegal when none matches).
Encoding EncodingOf(u32 token) noexcept;

/// Bytes of an encoding without literals or SDWA/DPP dwords.
u32 EncodingLength(Encoding encoding) noexcept;

} // namespace GcnV2
