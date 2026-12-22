// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: strongly connected components that make a CFG irreducible.
#pragma once

#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"

namespace GcnV2::Cfg {

/// Marks every reachable block of an SCC with more than one entry (the definition of an
/// irreducible flow graph) and returns the number of such SCCs. A single-entry SCC with a
/// self-loop is reducible and is not marked.
void MarkIrreducibleSccs(const Program& program, const Dominators& dominators,
                         std::vector<u8>& irreducible, u32& count);

} // namespace GcnV2::Cfg
