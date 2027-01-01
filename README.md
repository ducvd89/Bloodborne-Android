<p align="center"><a href="https://paypal.me/Ducvd89"><img src="docs/donate/buy-me-a-claude-token.svg" alt="Buy me a Claude token" height="48"></a></p>

<h1 align="center">Bloodborne-Android</h1>

<p align="center">
  <b>Bloodborne on Android</b>, for Snapdragon (Adreno) phones and handhelds.<br><b>Mali GPUs are not supported:</b> the Mali driver is in the app for testing only and does not run the game yet.
</p>

<p align="center">
  <a href="https://github.com/ducvd89/Bloodborne-Android/releases/latest"><img src="https://img.shields.io/github/v/release/ducvd89/Bloodborne-Android?label=download&color=8b1e1e" alt="Latest release"></a>
  <img src="https://img.shields.io/badge/Android-9%2B-3ddc84?logo=android&logoColor=white" alt="Android 9+">
  <img src="https://img.shields.io/badge/GPU-Adreno%206xx%20%7C%207xx%20%7C%208xx-d6a64a" alt="Adreno">
  <img src="https://img.shields.io/badge/Mali-not%20supported%20(testing%20only)-lightgrey" alt="Mali: not supported (testing only)">
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-GPL--2.0--or--later-blue" alt="GPL-2.0-or-later"></a>
</p>

<table align="center">
  <tr>
    <td align="center" width="50%"><img src="docs/images/ayn-thor-atlas.jpg" alt="Bloodborne on the AYN Thor with the Hunter's Atlas map on the second screen"><br><sub>AYN Thor · Snapdragon 8 Gen 2 · Hunter's Atlas map on the second screen</sub></td>
    <td align="center" width="50%"><img src="docs/images/find-n5-minimap.jpg" alt="Bloodborne with the on-screen controller and the floating mini map on the Oppo Find N5"><br><sub>Oppo Find N5 · Snapdragon 8 Elite · on-screen controller and floating mini map</sub></td>
  </tr>
</table>

A port of Bloodborne (PS4, **v1.09**), not an emulator. Experimental. You need your own copy of the game.

> **New in 2.5.4: hidden objects are skipped, and settings that change without a restart.** Groups of objects behind walls are no longer drawn, as on the PS4, and the end of each frame no longer stops the drawing threads: less work for the phone. In **Graphics settings** the FPS limit, VSync, sharpening, the FPS counter and the switch between GSR 2 and FSR 3.1 apply at once. The FPS counter shows the game's own frames, with a second line for frame generation. MAKO-FG is updated to V1.34. The CPU core choice moved to **Debug options**. No native code rebuild is needed from 2.5.2 or 2.5.3.

> **New in 2.5.3: less smearing with GSR 2, and controller opacity.** Hats, heads and weapons no longer smear while you move, and brick lines and walls jiggle less while the camera moves. **Menu → Controls → Controller opacity** makes the on-screen buttons fainter. On chips with three kinds of CPU cores each thread now stays on the cores that suit it: the AYN Thor runs about 4-5 °C cooler (Debug options, under the CPU cores, turns it off). No native code rebuild is needed from 2.5.2; from an older version the app asks for it once. Updates in place from 2.5.2.

> **New in 2.5.2: no more sinking into the ground, and a new shader translator.** Model detail goes back to **Game default** once with this update: "Lowest", the default until now, could draw the ground above the one you walk on. The new shader translator (v2) is on for the game's compute shaders: **if the game crashes or stays black, turn off Menu → Debug options → Shader translator v2.** A rare freeze while loading now repairs itself. After this update the app asks you to **rebuild the native code once**, as in 2.5.1. Updates in place from 2.5.1.

> **New in 2.5.1: a native code rebuild is required, steadier cloth, plants and effects, and Turnip Gen8 V41 Patched.** After this update the app asks you to **rebuild the native code once**: connect the charger. It takes about 30 seconds on a Snapdragon 8 Gen 2 when the app still has the files of its last build, about 7 minutes otherwise. Your saves and settings stay. Native code made by an older version, or on a PC, no longer starts the game. Cloth, plants and effects now move at the right speed when the frame rate changes. The bundled Adreno driver is now StevenMXZ's Turnip Gen8 V41 Patched, and the swapped red and blue with V41 drivers are fixed. Bloodframe 2.1.0 adds an experimental LSFG 4.0 model, which costs more than LSFG 3.1 in performance mode. (2.5.0 was withdrawn: its LSFG 4.0 was too slow.) Updates in place from 2.4.2 and 2.5.0.

> **New in 2.4.2: Infinite Health for you only, a log for black screens, and Turnip Gen8 V39 Patched.** With the Infinite Health cheat on, hostile human NPCs and hunters (Father Gascoigne, Henryk) can be defeated again: only your HP is refilled. If the game shows no picture 90 seconds after it starts, the log now records where each of its threads is, so a black screen can be reported with Menu → Report a problem. The bundled Adreno driver is now StevenMXZ's Turnip Gen8 V39 Patched (installed on the first start). No native code rebuild is needed. Updates in place from 2.4.1.

> **New in 2.4.1: less CPU work, a cooler phone.** Pages the game rewrites every frame stay writable instead of trapping each write (on the AYN Thor about 8% less CPU time for the game at the same frame rate), the GPU library is built with link-time optimization, and pixel shaders let the driver fuse arithmetic. Updates in place from 2.4.0.

> **New in 2.4.0: fewer shader stutters and faster starts.** The GPU driver's compiled pipelines are kept between sessions, the pipelines you used last time are prepared on several threads before the game starts (the rest in the background), and on Qualcomm's own driver the GPU clock no longer drops between frames while the phone is cool. The game now pauses only when it is not on screen: touching the Thor's second screen no longer pauses it. Updates in place from 2.3.0.

> **New in 2.3.0: Bloodframe 2.0 with MAKO-FG, and a new signing key.** Bloodframe can now run MAKO-FG, a frame generation model included with the app that needs no `Lossless.dll` (Menu → Bloodframe → Model). The bundled Adreno driver is now Turnip Gen8 V39. **2.3.0 is signed with a new key: uninstall the old app and install this one** (back up your saves first with Menu → Back up saves); see the release notes.

> **New in 2.1.0 (Beta 1): the app builds the game's native code on the phone.** Since 2.0.0 the game runs as native ARM64 code made from **your own game files**. The app does it itself: when the native code is missing, the app asks, and a few minutes later the game starts.

## How to get the game running

1. **Install the APK** from [Releases](https://github.com/ducvd89/Bloodborne-Android/releases/latest).
2. **Put the game on the phone.** Either **Install from PKG** (the base game PKG and the 1.09 update PKG; it is offered when you choose the game folder), or choose a folder that already holds an extracted 1.09 game (`eboot.bin`, `sce_module/`, `sce_sys/` and the rest) with Menu → **Game folder**. Use the original 1.09 `eboot.bin`: pre-patched 60 FPS ones crash in the gestures menu. Tested with **CUSA03173**; other 1.09 releases should work but are untested.
3. **Start the game.** The first time, the app says **Native code needed** and offers **Build on this phone** or **Quit**. Choose **Build on this phone** and follow the steps below. When it is done, **Start game**.

## Native code (required)

The game's x86-64 code is translated to ARM64 ahead of time, once, into a file `libbbaot.so` (with `libbbaot.json`, which says which game build and which tool it came from). The app has no x86 emulator, so **the game does not start without it**. The translation is made from the game's own program, so it belongs to the game's copyright holders: **it cannot be downloaded from here or anywhere else, and the app builds it on your phone from your own game.** Nothing is uploaded; everything runs on your phone. **Never share the files it writes.**

### Building it

Menu → **Native CPU** → **Rebuild on this phone**, or the **Build on this phone** choice of the **Native code needed** dialog. The app runs its built-in compiler (the Rebuild Tool, source in [tools/recomp](tools/recomp)) on the game image it already made, and writes `libbbaot.so`.

| | |
|---|---|
| **Time** | About **7 minutes** on a Snapdragon 8 Gen 2 (AYN Thor) with the charger connected. Other phones differ; the dialog shows its estimate for your phone. |
| **Heat** | The fast cores run at full speed for the whole build. The CPU reaches about **95 °C**: take the phone out of its case and do not hold it on your lap. |
| **Charger** | Connect it. The app asks you to confirm if you build on the battery, which is slower and uses a lot of it. |
| **Memory** | About **4 GB of free RAM** (the app picks 1 to 4 parallel jobs to fit your free memory; the game is closed first). With less than about 1.5 GB free the build does not start: close other apps, then **Try again**. |
| **Storage** | About **1 GB free** in the app's storage while it works, about 130 MB for the result. When there is not enough, free some space, then **Try again**. |
| **Phone** | arm64 only. |

What you see: two confirmations (the phone will get hot; the charger), then a progress bar with the stage, the time left, the time elapsed, the CPU temperature (when the phone lets the app read it), the charger and the memory used. **Run in background** closes the dialog and the build goes on with a notification; you can use other apps, but do not close Bloodborne from the recent apps. **Cancel** stops it and keeps the finished parts. If a build stops for any reason (cancel, a crash, the phone restarted), the next start offers **Continue the build** and goes on where it left off. If it fails, the dialog shows the reason with **Retry** and **Report a problem**.

When it is done the app checks the result (game build, ABI version, checksum), installs it, and also keeps a copy in the game folder's `aot/` so the folder always holds the current library.

### When you have to build it again

- **After an app update that changes the ABI version.** 2.1.0 does (ABI 2): libraries from before it are refused, and the app asks for a rebuild once. This also brings the fix for the game stopping with `guest trap (0x800d0b, 0x287188a)`.
- **After a fix in the tool** that the app tells you about the same way (a new ABI version).
- **After an app update that changes the game hooks** (`catalog_hash` in `libbbaot.json`). The game does not start, online or offline, until the code is rebuilt once: **Native code needed**, then build it again. With the build files of the last build kept it is usually much shorter than the first build. Saves are not touched. A later app version may only offer the rebuild (**Update now** / **Later**) instead.
- **When the game changes:** another game build in the folder (the library has to be built from the **same game build**, the original 1.09 `eboot.bin`).
- **When the library is damaged** (the checksum does not match) or its two files do not belong together.
- If the game stops with *"native code is missing an entry"*, send `logs/aot-misses.log` (Menu → **Report a problem**), so that the gap can be closed.

The app keeps a copy of the library in the game folder's `aot/`, so a game folder moved to a new phone brings it along.

### If something goes wrong

- **The build stops with a message:** the dialog shows it. Out of memory (the phone's memory manager killed it): close other apps and **Retry**; the finished parts are kept. Too hot: let it cool, **Retry** later. Anything else: **Report a problem**; the report includes the build's log.
- **The build cannot start:** the dialog says why (too little free memory or storage). Free it, then **Try again**.
- **"This game is not supported":** the game is not 1.09, the update is not merged in, or the `eboot.bin` is a patched one. Use the original 1.09 files.
- **The app says the library is "not for this game" or has "another ABI version":** build again from the game files you play.
- **The game stops with "the game stopped itself after an internal error (panic)":** no native code is missing: the game's own error check fired (the message after it is the game's text). Report it with the log.

## Features

- **Native ARM64 game code** (2.0.0), **built on the phone** (new in 2.1.0): no x86 emulator, no translation while you play (see the guide above).
- **Snapdragon GSR 2 upscaling** (default since 0.11.0): Qualcomm's upscaler made for Adreno, about 1.1 ms per frame on the Thor. FSR 3.1 is also available.
- **Bloodframe frame generation**: 2x to 4x with FP16 and low input lag, with Lossless Scaling (needs your own `Lossless.dll`; LSFG 3.1, or the experimental LSFG 4.0) or the experimental MAKO-FG model (a free download in the app). It pauses by itself while a movie plays.
- **Any screen shape and resolution**: aspect ratio Auto, 4:3 to 32:9, and output from 360p up to your screen's own size.
- **Real game speed** down to 20 FPS, instead of slow motion below 30.
- **GPU driver included**: Turnip for Adreno 6xx/7xx and 8xx, picked for you.
- **Controls**: on-screen controller, physical controllers, **button remapping** and **controller vibration** (new in 2.0.0).
- **Game language** (new in 2.0.0): pick the game's own language in Game settings.
- **Mods** (.zip, .7z, .pkg) and **cheats** (infinite health and items).
- **Online play** (1.2.0): co-op, PvP, notes and bloodstains through the community servers **Seamless Hunt** (account from seamlesshunt.com) or **The Hunter's Dream** (Discord sign-in). Online status badge on the game screen; cheats and pause are off while you play online. Seamless co-op is available as an experimental option.
- **Hunter's Atlas live map** (1.1.0): your position, floors, lamps, pickups and NPCs on a second screen (the AYN Thor's other screen, or an external display), or as a floating mini map over the game. Based on [Hunter's Atlas](https://github.com/MikeTat1988/HuntersAtlas) by MikeTat1988; the map data (about 34 MB) is downloaded when you turn it on and updates itself.
- **Route finding on the map** (1.2.0): tap a lamp, item, NPC or any spot to get a route drawn as footprints, with ladders, lifts, drops, levers and doors (open, closed, which side opens). Hold the mini map for 2 seconds to open the full map over the game.
- **Pause game** from the side menu; the game also pauses on its own when you leave the app or the screen turns off.
- **Unified memory** (1.0.0): vertex and index data is shared by the game and the GPU instead of kept twice, about 8% less RAM.
- **Updates and bug reports from the app's menu.**

## Devices

| Tested | SoC | GPU |
|---|---|---|
| AYN Thor | Snapdragon 8 Gen 2 | Adreno 740 |
| Oppo Find N5 | Snapdragon 8 Elite | Adreno 830 |

Other Adreno 6xx/7xx/8xx devices are untested. **Mali is not supported** (PanVK is included for testing only; please don't report Mali bugs). Needs Android 9+; tested with 16 GB RAM. **2.1.0 Beta 1 is a beta:** the native code and the phone build were measured on the AYN Thor (Snapdragon 8 Gen 2); other phones may build more slowly.

## Install and update

1. Install the APK from [Releases](https://github.com/ducvd89/Bloodborne-Android/releases/latest).
2. Put the game on the phone and build its native code ([how to get the game running](#how-to-get-the-game-running)).

Updating keeps your saves, settings, mods and game folder. **Updating from 2.0.x to 2.1.0 needs the native code built again once** (ABI 2): the app asks when you start the game. Update checks in the menu only offer final releases, so install a Beta by hand.

On ColorOS / OxygenOS a "Security warning" may appear at launch: tap **Got it**.

## Menu

Swipe in from the left edge or press Back.

- **Game**: Back to game, **Pause game** / Play game, Game settings (game language, skip intros and the online screen, free camera, debug menu), Cheats, Mods, **Hunter's Atlas** (map on/off, second screen or floating mini map, opacity, size, footprint size), **Online** (server, account, connection test), **Native CPU** (status of the native code, **Rebuild on this phone**, import it).
- **Graphics**: aspect ratio, resolution, upscaler, FPS limit (the game's own frames; frame generation multiplies them: 30 with 2× shows 60), effects; **Bloodframe**; GPU driver.
- **Controls**: on-screen controller, its layout (also moves and resizes the mini map) and its opacity, **Remap buttons** for gamepads, controller vibration on/off. Drag outside the buttons to turn the camera.
- **Storage**: game folder, back up and restore saves.
- **App**: Report a problem, Check for updates, Debug options (turn off unified memory if you see new glitches or crashes).

## About the native code

- **Without a matching `libbbaot.so` the game does not start.** The app checks at every start: the installed library is used when it fits the game (game build, ABI version 2, checksum, and hook catalogs that this app version accepts); else the `aot/` folder in the game folder is imported when it fits; else the **Native code needed** dialog opens (once per game folder; close it and a full-screen message with a **Rebuild native code** button stays). Menu → **Native CPU** shows what is installed and whether it fits.
- **Installing PKGs on the phone** (**Install from PKG**) extracts the game; the native code comes next, from the dialog.
- Details of the compiler and its file formats: [tools/recomp/docs/COMPILER.md](tools/recomp/docs/COMPILER.md).

## Settings and performance

The defaults are tuned on the AYN Thor: **GSR 2 Performance** at 1080p output (a 960×540 scene), costly effects off, the game's own model detail, 60 FPS limit. Updating from 0.10.x or older switches the upscaler to GSR 2 once; you can change it back in Graphics settings.

- **Upscaler presets** set the scene size relative to the output: Quality 67%, Balanced 59%, Performance 50%, Ultra Performance 33%.
- **Model detail**: "Lowest" draws distant models from their roughest version and keeps near ones whole; "Lower" takes every model one step down, near ones too.
- **Above 1080p** uses much more memory: stay at 1080p or below with less than 12 GB of RAM.
- **Keep game speed when FPS drops** (on): the game keeps its speed down to 20 FPS. Turn it off if physics misbehave.
- **Skip hidden objects** (Menu → Debug options, on; `cull_hidden=0` in `bbport.ini` or `BB_CULL_HIDDEN=0` turns it off): groups of objects the game finds hidden behind walls are not drawn, as on the PS4. Turn it off if objects appear late or flicker.

## Bloodframe

Bloodframe is this port's frame generation engine ([ducvd89/bloodframe](https://github.com/ducvd89/bloodframe), based on lsfg-vk 1.0, MIT). The Bloodframe page picks the model:

- **Lossless Scaling (LSFG 3.1)**, the default, with the shaders from your own `Lossless.dll`; the page can download it through Steam sign-in. The `Lossless.dll` of Lossless Scaling 3.3 or newer has no ready-made SPIR-V shaders, so LSFG 3.1 then runs from shaders Bloodframe translates.
- **Lossless Scaling (LSFG 4.0, experimental)**: needs the `Lossless.dll` of Lossless Scaling 3.3 or newer. It has one model (performance mode does not apply), and 3x and 4x cost little more than 2x. If it cannot start, LSFG 3.1 runs instead. Not tested on a device with this app yet.
- **MAKO-FG (experimental, Bloodframe 2.0)**: no `Lossless.dll`. The app includes the MAKO-FG V1.34 model files, unchanged (about 190 KB, checked against fixed SHA-256 checksums): **MAKO FG by Eugenio Segala**, [CC BY-NC 4.0](https://creativecommons.org/licenses/by-nc/4.0/), non-commercial use only. Bloodframe runs the released MAKO-FG blend with its own motion estimation, not the official MAKO-FG runtime. On the AYN Thor: about 5 ms of GPU time per frame at 2×; with the FPS limit at 30 it held 30 real + 30 generated frames/s at a heavy spot.

Recommended: **2×, performance mode on, FP16 on** (the defaults). Works best at 30 FPS or more. It works with any upscaler, and changes apply while you play. Details: [docs/ANDROID_LSFG.md](docs/ANDROID_LSFG.md).

## GPU drivers

On **Automatic** the app uses its bundled driver for your GPU:

| GPU | Driver |
|---|---|
| Adreno 6xx / 7xx / 8xx | Turnip Gen8 V41 Patched by StevenMXZ |
| Mali G610+ (Android 15+) | PanVK V3.2, **testing only** |

The phone's own Adreno driver does not run the game yet (black screen). You can also download other drivers (our Turnip 26.3.0, StevenMXZ's 26.3.0-R6 and R6 One UI) or install any adrenotools driver zip from the menu.

## Reporting problems

Menu → **Report a problem** saves a logs zip (device, settings, logs; no saves or game files) and can open a GitHub issue with it attached.

## How it works

The game's own `eboot.bin` runs on the phone as native ARM64 code: the Rebuild Tool compiled its x86-64 code ahead of time (`libbbaot.so`), once, on the phone inside the app, and nothing is translated while you play. Its calls to PS4 system libraries go to native replacements, and its GPU commands and shaders are translated to Vulkan by shadPS4's renderer as [bloodborne_pc](https://github.com/deadinside28/bloodborne_pc) tailored it. Everything is a plain Android (NDK) program: no Linux system, Wine or Box64.

```mermaid
flowchart LR
  app["Android app<br>menu, screen, sound, input"] --> game
  subgraph game["Game process (ARM64)"]
    eboot["eboot.bin (x86-64)<br>as native ARM64 (libbbaot.so)"] --> rt["PS4 libraries<br>(native)"] --> gpu["Renderer → Vulkan<br>GSR 2 / FSR 3.1, Bloodframe"] --> drv["Turnip driver"]
  end
  gpu -- "frames" --> app
  files["Your game files (1.09)"] --> tool["Rebuild Tool, once<br>(in the app)"] --> eboot
```

## Build

```bash
git clone --recursive https://github.com/ducvd89/Bloodborne-Android.git
cd Bloodborne-Android
bash tools/android/build_bionic_deps.sh      # once: NDK and native libraries
bash tools/android/build_bionic.sh           # the game process and tools
bash tools/android/build_release_apk.sh      # the APK
```

The Rebuild Tool's source is in `tools/recomp`. The APK carries its pinned Android build (`libbbrecomp.so`, `bundle/`, licenses: the v1.3.0 release of the tool's former, archived repository [Bloodborne-android-rebuild-tool](https://github.com/ducvd89/Bloodborne-android-rebuild-tool), commit 6ebb33b, checked by sha256 in `tools/android/fetch_recomp_android.sh`, which the build runs); the hook and patch lists (`variants/`) are taken from `tools/recomp/variants`.

On a Mac (Apple Silicon or Intel): `bash tools/android/macos/setup.sh` once (Homebrew packages, the Android SDK and NDK, header-only libraries), then `bash tools/android/macos/build.sh` (or `deps`, `bionic`, `apk`, `release`).

More in [docs/ANDROID_THOR.md](docs/ANDROID_THOR.md). The Linux PC build: [bbport's README](https://github.com/deadinside28/bloodborne_pc).

## Credits

Based on bbport by deadinside28 — https://github.com/deadinside28/bloodborne_pc

[bloodborne_pc](https://github.com/deadinside28/bloodborne_pc), [shadPS4](https://github.com/shadps4-emu/shadPS4), [ARM_bloodborne_pc](https://github.com/MaSieS4Fun/ARM_bloodborne_pc), [FEX-Emu](https://github.com/FEX-Emu/FEX) (its front end builds the native code in the Rebuild Tool; the CPUID model is ported from it, MIT), [fexdroid](https://github.com/cobrabm12/fexdroid), [Mesa](https://gitlab.freedesktop.org/mesa/mesa), [mesa-unified](https://github.com/whitebelyash/mesa-unified), [StevenMXZ's Turnip builds](https://github.com/StevenMXZ/Adreno-Tools-Drivers), [panvk-kbase-android](https://github.com/JICA98/panvk-kbase-android), [Snapdragon GSR](https://github.com/SnapdragonStudios/snapdragon-gsr) (Qualcomm, BSD-3-Clause), [FSR-Vulkan](https://github.com/FireBurn/FSR-Vulkan), [lsfg-vk](https://github.com/PancakeTAS/lsfg-vk) by PancakeTAS and [GameNative's fork](https://github.com/Ragnarok93/lsfg-vk-android), [GoldHEN cheats](https://github.com/GoldHEN/GoldHEN_Cheat_Repository) (Shiningami), [Hunter's Atlas](https://github.com/MikeTat1988/HuntersAtlas) by MikeTat1988 (live map, map generator and art, GPL-2.0), [BBSC](https://github.com/CLSAMG22/BBSC) (seamless co-op), [droogie/bbhost](https://github.com/droogie/bbhost) (The Hunter's Dream backend, GPL-3.0-or-later). Online servers run by [Seamless Hunt](https://seamlesshunt.com) and [The Hunter's Dream](https://thehuntersdream.com), who are not affiliated with this app.

The idea of one query per measured draw (Skip hidden objects) comes from [Lantern Engine by Awaken](https://github.com/Awakenchan/LanternEngine): ideas were borrowed, the code is our own.

Licensed under [GPL-3.0-or-later](LICENSE), with bbport's [additional terms](ADDITIONAL_TERMS.md) for the code taken from it after its 0.7 release (see [NOTICE](NOTICE)); third-party notices in [THIRD_PARTY_LICENSES.txt](tools/android/frontend/THIRD_PARTY_LICENSES.txt). Not affiliated with Sony Interactive Entertainment, FromSoftware, Qualcomm, Valve or the developers of Lossless Scaling.
