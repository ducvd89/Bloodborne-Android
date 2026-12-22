// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "shader/v2/decode/isa.h"

namespace GcnV2 {

/// Counts, types, class and length from the instruction's format. False when the table has no
/// format for this opcode (the old decoder aborts the process, or throws when
/// g_bb_assert_throws is set; v2 reports it).
bool ApplyFormat(Inst& inst, Encoding encoding);

/// Operand types the format table does not express.
void FixOperandTypes(Inst& inst);

} // namespace GcnV2
