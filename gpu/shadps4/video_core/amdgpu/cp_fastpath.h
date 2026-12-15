// SPDX-License-Identifier: GPL-3.0-or-later
// bbport: what a graphics register packet does to the register file (shared by the GPU command
// thread's walk and the draw-preparation workers), and the batched register walk over a run of
// such packets (BB_CP_FASTPATH; upstream bloodborne_pc 0.8, from bine).
//
// BB_CP_FASTPATH (default on) consumes a run of filler, plain NOP, CONTEXT_CONTROL, ACQUIRE_MEM,
// PFP_SYNC_ME, SET_{CONFIG,CONTEXT,SH,UCONFIG}_REG, INDEX_TYPE, NUM_INSTANCES and
// INDEX_BUFFER_SIZE packets in one pass: no per-packet command check, pipe drain test or opcode
// switch of the regular walk. Anything else (draws, fences, NOPs with a payload, the compute SH
// range, a packet cut short) stops the run and goes to the regular walk.
// =0: the regular walk only. =verify: every packet is applied both ways (the regular way is the
// reference and its result kept) and the first difference is printed (CpFastPath::Stats counts
// them all).
#pragma once

#include <array>
#include <atomic>

#include "common/types.h"
#include "video_core/amdgpu/cb_db_extent.h"
#include "video_core/amdgpu/regs.h"

namespace AmdGpu {

union PM4Header;

namespace Pm4Regs {
/// The running checksum of register packets (equal checksums at a draw: equal register files).
u64 HashPacket(u64 checksum, const u32* words, u32 count);
/// The register effects of a type-3 packet; `dirty` records the blocks written.
void ApplyPacket(Regs& regs, const PM4Header* header, u64& checksum, RegDirty* dirty);
/// SET_CONTEXT_REG of a color or depth target's base: the extent hint in the NOP the guest
/// driver puts after it (the packet's walk on the GPU command thread).
void ApplyContextHints(const PM4Header* header, std::array<CbDbExtent, NUM_COLOR_BUFFERS>& cb,
                       CbDbExtent& db);
} // namespace Pm4Regs

namespace CpFastPath {

enum class Mode : u8 { Off, On, Verify };
/// BB_CP_FASTPATH: unset or 1 = On, 0/off/false = Off, verify = Verify.
Mode GetMode();
/// The same from a value (tests); null = unset.
Mode ParseMode(const char* value);

/// What the walk changes: the GPU command thread's register file and what it keeps beside it.
struct State {
    Regs* regs;
    RegDirty* dirty;
    u64* checksum;
    std::array<CbDbExtent, NUM_COLOR_BUFFERS>* cb_extent;
    CbDbExtent* db_extent;
};

/// Counted in verify mode only.
struct Counters {
    std::atomic<u64> packets{0};    ///< packets the fast path consumed
    std::atomic<u64> runs{0};       ///< runs of them (calls that consumed anything)
    std::atomic<u64> verified{0};   ///< register packets compared (verify)
    std::atomic<u64> mismatches{0}; ///< of them, with a difference (verify)
};
Counters& Stats();

/// Consumes the run of packets the fast path handles from `at` (never past `end`); returns where
/// it stopped: `at` when the packet there needs the regular walk. `interrupt` (the command queue's
/// count): the run stops when it is not zero, so commands run between packets as before.
const u32* Run(const State& state, const u32* at, const u32* end, Mode mode,
               const std::atomic<u32>* interrupt = nullptr);

} // namespace CpFastPath

} // namespace AmdGpu
