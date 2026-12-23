// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: the Infinite Health cheat for the local player only (issue #247), done from the frame step.
#pragma once

#include <cstdint>

namespace BbCheats {
/// The image (bbgpu_patch_image, at load): the game's data the refill reads.
void SetImage(unsigned char* image);
/// The switch (bbgpu_cheat_health, from probe.c's cheat_poller).
void SetHealth(bool on);
/// The switch (bbgpu_cheat_keep_echoes, from probe.c's cheat_poller).
void SetKeepEchoes(bool on);
/// Once a frame, on the game's main loop thread (BbFrameRate's FrameStep): the refill when on.
void OnFrame();
} // namespace BbCheats
