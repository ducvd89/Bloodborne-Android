// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: settings that change while the game runs (BB_LIVE_FILE, bbport/live.state on Android).
//
// bbport.ini is read at start (run-bionic.sh, BbSettings::Load). When the app's Graphics settings are
// applied with only such settings changed, it writes them to this file too, whole, as the same
// key=value lines, and the video out's present thread picks them up: fps_limit, speed_floor, vsync,
// sharpen, sharpness, show_fps, upscaler (between FSR 3.1 and GSR 2: the scene's size is the same).
// The start removes the file. SettingsDialog.java (LIVE) has the same list.
#pragma once

namespace BbLive {

/// Present thread, as often as it likes: the file is looked at four times a second.
void Poll();

/// Frames per second let through, the game's own frames only; 0: no limit. BB_FPS_LIMIT at start.
unsigned FrameLimit();
/// VSync as the player set it. BB_VSYNC=1 at start.
bool Vsync();

} // namespace BbLive
