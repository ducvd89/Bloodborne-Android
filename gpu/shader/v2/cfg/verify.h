// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: coverage check of the structured tree. Every reachable block has to
// appear exactly once (an explicit duplicate would be a correctness bug, not a valid plan).
#pragma once

#include <string>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"
#include "shader/v2/cfg/structure.h"

namespace GcnV2::Cfg {

struct Coverage {
    std::vector<u32> count; ///< per block
    u32 duplicates = 0;
    u32 missing = 0;
    u32 covered = 0;
    u32 max_depth = 0;
    bool ok = false;
};

/// Walks the tree, validates every block reference and requires exactly one occurrence of each
/// reachable block. Unreachable blocks must not occur. False (and `error`) when that fails.
[[nodiscard]] bool VerifyTree(const Program& program, const Tree& tree, Coverage& out,
                              std::string* error = nullptr);

} // namespace GcnV2::Cfg
