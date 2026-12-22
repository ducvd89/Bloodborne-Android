// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
// bbport translator v2: lightweight flat CSR def-use index over an Ir::Program.
#pragma once

#include <span>
#include <vector>

#include "shader/v2/ir/program.h"

namespace GcnV2::Ir {

enum class UseKind : u8 {
    Inst,
    Phi,
};

struct Use {
    UseKind kind = UseKind::Inst;
    u32 block = NoBlock; ///< IR block order (`Block::order`, index in `Program::blocks`)
    u32 index = 0;       ///< index in `Block::insts` (UseKind::Inst) or `Block::phis` (UseKind::Phi)
    u32 arg = 0;         ///< operand index in `Program::Args(inst)` or slot in `Program::Incoming(phi)`

    bool operator==(const Use&) const noexcept = default;
};

struct UseRange {
    u32 begin = 0;
    u32 count = 0;
};

struct UseIndex {
    std::vector<UseRange> ranges; ///< indexed by ValueId (size == program.values.size())
    std::vector<Use> pool;        ///< contiguous flat array of all uses, grouped by ValueId

    [[nodiscard]] std::span<const Use> UsesOf(u32 value_id) const noexcept {
        if (value_id >= ranges.size() || ranges[value_id].count == 0) {
            return {};
        }
        const UseRange r = ranges[value_id];
        return {pool.data() + r.begin, r.count};
    }

    [[nodiscard]] std::span<const Use> operator[](u32 value_id) const noexcept {
        return UsesOf(value_id);
    }

    [[nodiscard]] u32 Count(u32 value_id) const noexcept {
        return value_id < ranges.size() ? ranges[value_id].count : 0;
    }

    [[nodiscard]] bool HasUses(u32 value_id) const noexcept {
        return Count(value_id) != 0;
    }
};

/// Builds a flat CSR def-use table mapping every SSA ValueId in `program` to the span of its
/// instruction and phi users in deterministic block/index/operand order.
[[nodiscard]] UseIndex BuildUses(const Program& program);

} // namespace GcnV2::Ir
