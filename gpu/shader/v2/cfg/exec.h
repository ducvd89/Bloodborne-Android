// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: EXEC divergence as a first-class property of blocks and edges.
#pragma once

#include <span>
#include <vector>

#include "common/types.h"
#include "shader/v2/cfg/cfg.h"

namespace GcnV2::Cfg {

struct ExecInfo {
    u32 divergent_blocks = 0;
    u32 divergent_edges = 0;
    u32 exec_writes = 0;
    u32 saveexec = 0;
    u32 restores = 0;
};

/// Marks a block divergent when a path to it narrows EXEC (any *_SAVEEXEC_B64, V_CMPX, an
/// AND/ANDN/XOR to EXEC) without a later restore. A saved-mask restore clears divergence when
/// the register was saved under a uniform mask; if it was saved under an outer narrowed mask,
/// restoring it keeps the block divergent. `s_mov_b64`/`s_or_b64` with -1 restores all lanes
/// (other SAVEEXEC forms with -1 are not identity and still narrow). This is a may-analysis: a
/// block that itself narrows EXEC is
/// divergent even if it restores before ending. Branch conditions that read VCC or EXEC
/// (`s_cbranch_vcc*`, `s_cbranch_exec*`) make both of their edges divergent. The analysis is
/// static; it does not try to prove a mask uniform.
void AnalyzeExec(std::span<const Inst> insts, Program& program, ExecInfo* out = nullptr,
                 std::span<const u8> skip_inst = {}, std::span<const u8> demote_inst = {});

} // namespace GcnV2::Cfg
