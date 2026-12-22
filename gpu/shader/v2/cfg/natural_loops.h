// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: natural loops from dominance back edges.
#pragma once

#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/dominators.h"
#include "shader/v2/cfg/loops.h"

namespace GcnV2::Cfg {

/// Adds one Loop per header. The body is the union of the natural loops of all back edges to
/// that header; `merge` is the lowest common post-dominator of the edges that leave the body.
void FindNaturalLoops(const Program& program, const Dominators& dominators, LoopInfo& out);

} // namespace GcnV2::Cfg
