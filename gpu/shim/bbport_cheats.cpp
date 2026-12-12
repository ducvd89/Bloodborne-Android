// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the Infinite Health cheat for the local player only (issue #247).
//
// cheats.bin's health hook (tools/android/build_patch_parts.py) refills HP in 0x18f7880, the
// per-frame update of every player-class character. Human NPCs and hunters (Gascoigne, Henryk) are
// player-class too (its caller runs it for the NPC players, vtable +0x1b8), so they became immortal.
// That hook's cave is compiled into every libbbaot.so (a variant keyed by the cave's bytes): changing
// it would make every player rebuild the native code. So its flag byte now stays 0 (probe.c's
// cheat_poller) and the refill is done here instead, once a frame from FrameStep (the main loop's step,
// a hook slot every libbbaot.so has), for the local player only: [[0x553e878]+0x60], the world
// character manager's local player, the test of the game's own IsLocalPlayer (vtable +0x1b0,
// 0x18c2d00). Its stats are [[player+0x3b0]+0x20]: HP at +0xf8, max HP at +0xfc. Without the frame
// hooks (BB_FRAME_HOOKS=0, or a site differs) cheat_poller sets the old flag: every character, as before.
#include "bbport_cheats.h"
#include "../bbgpu.h"

#include <atomic>
#include <cstring>

namespace BbCheats {
namespace {
std::atomic<unsigned char*> image{nullptr};
std::atomic<bool> health{false};

constexpr std::uint64_t WorldChrMan = 0x553e878; ///< data: the world character manager (null until a world is loaded)
constexpr std::uint64_t LocalPlayer = 0x60;      ///< its local player (a PlayerIns)
constexpr std::uint64_t ChrData = 0x3b0, Stats = 0x20, Hp = 0xf8, MaxHp = 0xfc;

/// A guest pointer at `at` (guest addresses are host addresses: the image and its heaps are mapped
/// where the game put them).
std::uint64_t Load(std::uint64_t at) {
    std::uint64_t v;
    std::memcpy(&v, reinterpret_cast<const void*>(at), sizeof(v));
    return v;
}
} // namespace

void SetImage(unsigned char* base) { image.store(base, std::memory_order_relaxed); }

void OnFrame() {
    if (!health.load(std::memory_order_relaxed)) return;
    unsigned char* base = image.load(std::memory_order_relaxed);
    if (!base) return;
    const std::uint64_t world = Load(reinterpret_cast<std::uint64_t>(base) + WorldChrMan);
    const std::uint64_t player = world ? Load(world + LocalPlayer) : 0;
    const std::uint64_t data = player ? Load(player + ChrData) : 0;
    const std::uint64_t stats = data ? Load(data + Stats) : 0;
    if (!stats) return;
    std::int32_t hp, max_hp;
    std::memcpy(&hp, reinterpret_cast<const void*>(stats + Hp), 4);
    std::memcpy(&max_hp, reinterpret_cast<const void*>(stats + MaxHp), 4);
    if (max_hp > 0 && hp < max_hp) std::memcpy(reinterpret_cast<void*>(stats + Hp), &max_hp, 4);
}

void SetHealth(bool on) { health.store(on, std::memory_order_relaxed); }
} // namespace BbCheats

extern "C" void bbgpu_cheat_health(int on) { BbCheats::SetHealth(on != 0); }
