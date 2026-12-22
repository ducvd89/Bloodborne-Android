// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2, step 3: a CPU interpreter of the SSA IR for ALU semantics tests. It
// evaluates one basic block over 64 lanes, with per-lane VGPRs and uniform SGPR/VCC/EXEC/SCC/M0;
// wave ops (Ballot, ReadLane, ReadFirstLane, WriteLane, Mbcnt) follow the GCN lane model.
#pragma once

#include <array>
#include <string>
#include <vector>

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

inline constexpr u32 WaveLanes = 64;

struct MachineState {
    std::array<u32, SgprCount> sgpr{};
    std::array<std::array<u32, WaveLanes>, VgprCount> vgpr{};
    u64 vcc = 0;
    u64 exec = ~u64{0};
    bool scc = false;
    u32 m0 = 0;
};

struct LaneValue {
    std::array<u64, WaveLanes> lanes{};
};

class Interpreter {
public:
    explicit Interpreter(const Program& program) : program{program} {}

    /// Evaluates `ir_block` and writes the final register values back into `state`.
    /// Memory/export opaque nodes read as zero; Phis are not executable (the step-3 tests use
    /// straight-line blocks, SSA phis are checked structurally).
    [[nodiscard]] bool RunBlock(u32 ir_block, MachineState& state, std::string* error = nullptr);

    [[nodiscard]] const LaneValue& Value(u32 value) const {
        return values[value];
    }

private:
    const Program& program;
    std::vector<LaneValue> values;
};

} // namespace GcnV2::Ir
