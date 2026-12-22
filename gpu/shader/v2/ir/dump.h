// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <string>

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

/// Human-readable SSA form; `max_blocks` 0 prints everything. Entry values and helper nodes are
/// included so a semantic mismatch can be traced back to one machine instruction.
[[nodiscard]] std::string Dump(const Program& program, u32 max_blocks = 0);

} // namespace GcnV2::Ir
