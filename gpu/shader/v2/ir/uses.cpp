// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-3.0-or-later
#include "shader/v2/ir/uses.h"

namespace GcnV2::Ir {

UseIndex BuildUses(const Program& program) {
    UseIndex index;
    const size_t num_values = program.values.size();
    index.ranges.assign(num_values, UseRange{});

    u32 total_uses = 0;
    for (u32 b = 0; b < program.blocks.size(); ++b) {
        const Block& block = program.blocks[b];
        for (const Phi& phi : block.phis) {
            for (const u32 val : program.Incoming(phi)) {
                if (val != NoValue && val < num_values) {
                    ++index.ranges[val].count;
                    ++total_uses;
                }
            }
        }
        for (const Inst& inst : block.insts) {
            for (const u32 val : program.Args(inst)) {
                if (val != NoValue && val < num_values) {
                    ++index.ranges[val].count;
                    ++total_uses;
                }
            }
        }
    }

    u32 offset = 0;
    for (UseRange& r : index.ranges) {
        r.begin = offset;
        offset += r.count;
        r.count = 0;
    }
    index.pool.resize(total_uses);

    for (u32 b = 0; b < program.blocks.size(); ++b) {
        const Block& block = program.blocks[b];
        for (u32 p = 0; p < block.phis.size(); ++p) {
            const std::span<const u32> incoming = program.Incoming(block.phis[p]);
            for (u32 a = 0; a < incoming.size(); ++a) {
                const u32 val = incoming[a];
                if (val != NoValue && val < num_values) {
                    UseRange& r = index.ranges[val];
                    index.pool[r.begin + r.count++] = Use{
                        .kind = UseKind::Phi,
                        .block = b,
                        .index = p,
                        .arg = a,
                    };
                }
            }
        }
        for (u32 i = 0; i < block.insts.size(); ++i) {
            const std::span<const u32> args = program.Args(block.insts[i]);
            for (u32 a = 0; a < args.size(); ++a) {
                const u32 val = args[a];
                if (val != NoValue && val < num_values) {
                    UseRange& r = index.ranges[val];
                    index.pool[r.begin + r.count++] = Use{
                        .kind = UseKind::Inst,
                        .block = b,
                        .index = i,
                        .arg = a,
                    };
                }
            }
        }
    }
    return index;
}

} // namespace GcnV2::Ir
