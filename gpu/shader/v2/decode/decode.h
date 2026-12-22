// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: GCN3 program decoder (bytes -> instructions), table-driven. This is
// the step-0 decoder of docs/TRANSLATOR_ARCHITECTURE.ru.md; it has no dependency on the old
// shadPS4 frontend.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

struct DecodeError {
    u32 offset = 0;
    std::string message;
};

/// Decodes every instruction of `code` into `out`. False on a malformed or unknown instruction;
/// `error` then says where and why. On success `out` holds the whole program.
bool DecodeProgram(std::span<const u8> code, std::vector<Inst>& out, DecodeError* error = nullptr);

} // namespace GcnV2
