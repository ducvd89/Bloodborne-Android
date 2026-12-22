// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <span>

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

/// Extra dwords after a 32-bit instruction. `offset` points past the instruction word; the
/// functions consume what the instruction needs and return false when the program ends first or
/// a DPP control value is reserved.
bool ReadLiteral(Inst& inst, Encoding encoding, std::span<const u8> code, size_t& offset);
bool ReadSdwa(Inst& inst, Encoding encoding, std::span<const u8> code, size_t& offset);
bool ReadDpp(Inst& inst, std::span<const u8> code, size_t& offset);

/// The DPP operation named by a DPP control dword.
bool GetDppOperation(const Dpp& dpp, DppOperation& operation) noexcept;

} // namespace GcnV2
