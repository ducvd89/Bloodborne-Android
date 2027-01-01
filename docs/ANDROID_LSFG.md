# Lossless Scaling frame generation on Android

The game runs as a native Android (Bionic) process, so Lossless Scaling's frame generation is no longer a Vulkan layer: this port's engine is **Bloodframe**, `libbloodframe.so`. Bloodframe is based on lsfg-vk 1.0 by PancakeTAS (MIT) via [GameNative's Android fork of it](https://github.com/Ragnarok93/lsfg-vk-android) (MIT). It lives in its own repository, [ducvd89/bloodframe](https://github.com/ducvd89/bloodframe) (private for now), which continues the fork's history; the game build fetches it at a pinned commit (`tools/android/build_bloodframe.sh`; the fork's licence ships with the app as `bloodframe-lsfg-vk.LICENSE.md`). Its small C API is `tools/android/lsfg/bb_lsfg.h` (the game's copy, checked against the pinned commit's). libbbgpu loads it with `dlopen` only when the multiplier is 2 or more. Lossless Scaling itself is not included: it needs your own copy (Steam, app 993090).

## Using it

1. Menu → **Frame generation** (right under Graphics settings): 2×, 3× or 4×, flow scale (0.25–1.0: lower is faster and the motion coarser), performance mode (the light model), **Half precision (FP16, faster)** (on by default, see below) and the **Model**: LSFG 3.1 (default), LSFG 4.0 (experimental, below) or MAKO-FG (below).
2. **Sign in with Steam** downloads just `Lossless.dll` from your own copy (QR code or name/password; nothing but the file is kept), or **Choose Lossless.dll…** copies one from your storage (a PC copy is `steamapps/common/Lossless Scaling/Lossless.dll`). The file lives in `files/bbport/Lossless.dll`; `/sdcard/Bloodborne/Lossless.dll` is used when there is no such copy.
3. Apply: it takes effect at once, while you play (no restart). Without a Lossless.dll the game logs one line (`Lossless Scaling frame generation: no Lossless.dll`) and runs without it.

It replaces FSR 3.1 frame generation (FSR 3.1 frame generation stays in Graphics settings, which needs a restart; the two menus lock each other while one is on). It sees only finished frames, without the game's motion vectors, so expect more artifacts around fast motion and the HUD than with FSR 3.1 frame generation. Messages are in `files/bbport/logs/android-game.log` (`LSFG: ...` for the state, `Bloodframe: ...` for the engine); `BB_LSFG_STATS=1` in `bbport/bionic-local.sh` logs real and generated frames a second, with the shader set in use (`FP16`, `FP32` or `FP32-DXBC`).

## LSFG 4.0 (experimental)

The **Model** choice has a third entry, **Lossless Scaling (LSFG 4.0, experimental)**. It runs on the AYN Thor (Adreno 740) and costs more GPU time than LSFG 3.1 in performance mode; turning it on stops the picture for about 2 seconds. Bloodframe's README has its GPU cost.

- **Needs** the `Lossless.dll` of Lossless Scaling **3.3 or newer** (shader resources 401-432). The same file serves LSFG 3.1.
- **One model, in full precision:** performance mode and FP16 do not apply (the app grays the switches out, the library ignores the settings). The motion search runs once per real frame and each generated frame is one pass, so Bloodframe says 3x and 4x cost little more than 2x.
- **Shaders:** there are no SPIR-V sets, so they are translated from the dll's DXBC. They run in FP32 (`FP32-DXBC` in the stats line): in half precision, which app version 2.5.0 used, the large ones took two to three times longer on the Adreno 740. The translation path is the one that ghosted on Adreno 830 for LSFG 3.1 (below); whether LSFG 4.0 is affected is unknown.
- **Flow scale** times the frame's shorter side must be at least 17 pixels, which every size the game renders satisfies.
- **Fallback:** when it cannot start (an older dll, an older `libbloodframe.so`, a driver that refuses its shaders or cannot run it), LSFG 3.1 runs until the game restarts, with one log line: `LSFG: LSFG 4.0 could not start (reason): LSFG 3.1 runs until the game restarts (the setting is kept)`. The saved setting is not changed; the app's menu row still names LSFG 4.0. After putting a newer dll in place, restart the game.

libbbgpu calls `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_LSFG4`. `lsfg.state` and bbport.ini say `model=lsfg4` / `lsfg_model=lsfg4`; without a state file, `BB_LSFG_MODEL=lsfg4`.

## MAKO-FG (experimental, Bloodframe 2.0)

The **Model** choice also offers **MAKO-FG (experimental)**. MAKO-FG needs no `Lossless.dll`:

1. **The APK carries the model:** `LICENSE` and `model/{weights.bin,transport.spv,ops.spv,mixture.spv}` (about 190 KB), unchanged, in `assets/mako-fg/`.
   - At build time, `tools/android/fetch_mako_model.sh` downloads them from the model's Hugging Face release at a pinned revision and checks each against the SHA-256 of Bloodframe's `mako/release.json`. `build_frontend.sh` packs them; `BB_SKIP_MAKO=1` builds without them.
   - At start, the app copies them into `bbport/mako-fg/` and checks them again (`MakoModel.java`).
2. **The licence:** **MAKO FG by Eugenio Segala**, CC BY-NC 4.0, non-commercial use only, plus its training data's non-commercial research-and-education condition, which passes to every user. It is shown on the Bloodframe page, and its full text is appended to the app's `THIRD_PARTY_LICENSES.txt`.
3. **Apply:** like Lossless Scaling, it switches live. `lsfg.state` gains `model=lsfg|lsfg4|mako`, and bbport.ini gains `lsfg_model`.

libbbgpu calls `bb_lsfg_init_v2` with `BB_LSFG_BACKEND_MAKO_EXPERIMENTAL` and the model folder (`BbLsfgState::FindMakoModel`: `BB_MAKO_MODEL` when it holds `weights.bin`, else `bbport/mako-fg/model`). The shared images are RGBA8, since MAKO-FG is SDR only. The log says `Bloodframe: MAKO-FG (experimental) x2, …` and `Bloodframe: MAKO-FG V1.34 blend, Bloodframe motion (…)`, and the stats line names the set `MAKO-FG`. A `libbloodframe.so` older than 2.0 has no `bb_lsfg_init_v2`, so frame generation stays off with a log line saying so.

What it is: Bloodframe's own runtime runs the released MAKO-FG blend with Bloodframe's own motion estimation. Its parts are:
- a luma pyramid, a coarse-to-fine search and a median filter;
- a divergence-based visibility prior;
- a static-HUD mask.

It is not the official MAKO-FG runtime, which is published only as x64/x86 Linux binaries. MAKO-FG's own motion search, thin-object stage, scene-cut logic and motion-reuse modes are not implemented.

- **Performance mode** narrows Bloodframe's motion search.
- **FP16** runs that search in half precision; the MAKO-FG blend has no half-precision mode and stays FP32.
- **Sync:** with sync files (Turnip), nothing waits on the CPU.
- `BB_MAKO_SYNC=host` forces the blocking path and `BB_MAKO_HUD=0` turns the HUD mask off. Both are test switches, read by Bloodframe.

Measured on the AYN Thor (Adreno 740, Turnip Gen8 V39) with a test build of the same backend, 1920×1080, 2×, flow 0.75, performance mode:
- 33–34 real + 33–34 generated frames/s, against 42 real without frame generation;
- about 4 ms of GPU time per real frame;
- 0.2 ms in the framegen call on the CPU;
- real frames ready about 29 ms after the flip.

Fast turns, repeating textures and scene cuts can show artifacts.

## Half precision (FP16) and the shader sets

A Lossless.dll before Lossless Scaling 3.3 carries every LSFG 3.1 frame generation shader three times, as resources of its RCDATA: the DXBC set (resource id N), a half-precision SPIR-V set (N + 49) and a full-precision SPIR-V set (N + 98). Bloodframe runs the dll's own SPIR-V whenever it can and translates the DXBC set (the fork's DXBC to SPIR-V translation) only as the last resort. The three sets, in the order they are tried:

1. **FP16 SPIR-V** (N + 49): the setting is on, the dll has the set and the GPU driver has `shaderFloat16` (the framegen device then enables it).
2. **FP32 SPIR-V** (N + 98): the setting is off, or anything above fails.
3. **DXBC (translated)**: a Lossless.dll without the SPIR-V sets (Lossless Scaling 3.3 or newer dropped them; Bloodframe checked 3.3.0.0), a module the build was not checked against, or a driver that rejects the SPIR-V sets.

Both SPIR-V sets are used as the dll has them; only the bindings are renumbered, from the dll's per-class numbers 0, 16, 32, 48 to consecutive ones, the order the framegen's descriptor layouts use. The modules may use only these capabilities beyond what the framegen device already requires: `Float16` for the FP16 set alone (the FP32 set must not need it), no 16-bit storage, no `Int16`, no extensions; a module that needs more, or a missing one, drops that set. Checked on the PC against a real dll: all 52 modules of each SPIR-V set (26 shaders in each of the two models) are there, pass `spirv-val`, match the framegen's descriptor layouts exactly after the renumbering and build as compute pipelines (RADV, NVIDIA). The FP32 set uses `Shader`, `StorageImageExtendedFormats`, `ImageQuery` and `StorageImageWriteWithoutFormat`; the FP16 set the same plus `Float16`.

A set is dropped for the whole run of the game, with a log line `Bloodframe: shaders FP16 SPIR-V | FP32 SPIR-V | DXBC (translated) (reason)` whenever the set in use changes (the engine's own line goes to logcat as `Bloodframe: shaders ...`). The reasons:

- FP16 is off in the setting (the FP32 SPIR-V runs);
- the Lossless.dll has no such set (an old version), or a module the build was not checked against;
- the GPU driver has no `shaderFloat16` (for FP16);
- the driver rejects a shader or pipeline of the set when the context is built (the first frames): the same call builds everything again with the next set.

With a 3.3 or newer dll, LSFG 3.1 therefore always runs from the translation, the path that ghosted on Adreno 830 (below); for the SPIR-V sets, keep the dll of an older version.

The setting is live like the others: a change starts frame generation again (a moment of the game paused, as for the flow scale). The state file has a fourth line, `fp16=1|0`. The stats line prints `FP16`, `FP32` (the FP32 SPIR-V) or `FP32-DXBC`.

## Adreno 8xx ghosting: fixed in 0.10.0

Up to 0.9.5, on Adreno 8xx (Oppo Find N5, Adreno 830) about 10-40% of the generated frames showed the picture doubled and shifted by ~50 px, as if a bogus smooth motion field warped the whole frame. Real frames, frame generation off, and the AYN Thor's Adreno 740 were clean. A host harness that ran the framegen on one static frame reproduced it (151 of 198 frames wrong on the N5), and the investigation (paused on 2026-10-10) ruled out: live config reloads, flow scale, performance mode, UBWC, intra-device sync (`TU_DEBUG=syncdraw`, `flushall`), ir3 optimisations, the gen8 vs main Turnip, early sync-file exports, the NaN/inf behaviour of the translated min/max/log2/exp2/fma, and the display scaling.

With Bloodframe in 0.10.0 the ghosting is gone on the Find N5 (user report, 2026-10-17, with the defaults: 2x, performance mode, FP16 on). Turning FP16 **off** there (user report, 2026-10-17) brought the ghosting back: with FP16 on the shaders are Lossless Scaling's own SPIR-V from the dll, with it off 0.10.0 still ran our DXBC to SPIR-V translation, which the earlier passes (mipmaps, beta[4]: 1024-thread workgroups with shared memory) went through. So the translation was the cause, not the 0.10.0 presentation changes.

Bloodframe c290275 therefore runs the dll's own full-precision SPIR-V (N + 98) for FP32 too, and translates DXBC only as the last resort (section above). **Tested on the Find N5** (user report, 2026-10-17, 2x, performance mode, FP16 off; the log said `Bloodframe: shaders FP32 SPIR-V`): no ghosting. Both precisions are clean there now; only an old Lossless.dll without the SPIR-V sets would still go through the translation.

## How a frame goes (gpu/shadps4/video_core/renderer_vulkan/vk_lsfg.cpp, vk_presenter.cpp)

For every real game frame, on the presenter's thread:

1. The final picture (before the overlay) is blitted into one of two input AHardwareBuffers (alternating) in a submission of its own; its semaphore is exported as a sync file.
2. `bb_lsfg_present` gives that sync file to the framegen, which runs on its own `VkDevice` of the same driver and physical device (made through the game's own `vkGetInstanceProcAddr`, so on the same Turnip), and makes the generated frames into output buffers. The call returns a sync file per generated frame and one for "done with the input buffers", which the next frame's copy waits for.
3. Each generated frame and then the real frame are blitted into swapchain buffers (waiting on the sync files on the GPU) and queued at once; only the hand-over to the app is spaced evenly over the real frame interval (`BB_LSFG_PACE=0` hands them over back to back).

Buffers change devices with queue-family ownership transfers to `VK_QUEUE_FAMILY_EXTERNAL`, as the fork's layer does. If a sync file cannot be exported or imported the call waits on the CPU (`BB_LSFG_SYNC=host` forces that); any other failure turns frame generation off and the game goes on with its own frames. The first four frames only fill the framegen's history.

## Latency

Nothing on the present thread waits for the GPU (`BB_LSFG_CHAIN=1`, the default): the copy of frame N waits on the GPU for the framegen's "done with the inputs" of frame N − 1, and its own signal, the sync file the framegen waits on before batch N, also covers (by submission order on the game's one queue) the presents of cycle N − 1 that read the output buffers batch N writes again. Each kind of semaphore is a ring of four, reused only once the submission that used it completed (a tick of the present scheduler; it never waits in practice). Until 0.9.5 the present thread waited at every frame for the last cycle's presents and copy: once the GPU was behind (a heavy scene, a large flow scale or the quality model) that wait plus the pacing sleep took the whole frame interval, the present thread became the bottleneck and up to 7 finished frames queued for it (the presenter's pool), ~200 ms late on screen. `BB_LSFG_CHAIN=0` brings those waits back.

While frame generation runs, the GPU command thread also waits while a game frame is out (`BB_LSFG_FRAMES`, 1 by default; 0: only the presenter's pool of 9 bounds them): the next frame's display buffer is made only once the last one was handed to the app, so the game is held back instead of queueing finished frames. It matters where the FPS limit holds the game back (the title screen at 60: the real frame complete 28 ms after its flip with 1, 44 ms with 2, 34 ms with frame generation off, where the present-side limiter keeps two frames waiting); where the GPU is the limit it changes nothing (27.4–30.2 FPS and the same latency with 1 or 2).

`BB_LSFG_LATENCY=1` (in `bionic-local.sh`) logs every 5 s, per mode, the mean and 95th percentile of each step of a game frame in ms after its flip reached the video out driver: the game's submission (negative), the present thread's start, the GPU done with the frame, the copy into the framegen's input (recorded, done), the framegen done, the first generated frame handed to the app and complete, the real frame handed to the app and complete, and how many frames waited for the present thread (`vk_frame_latency.h`). A file `lsfg.state.tune` next to the state file (`chain=0|1 pace=0|1 frames=N`) overrides those switches for every new frame generation (every change of the state file makes one), for comparisons in one place of the game.

Measured on the AYN Thor (Adreno 740, Turnip 26.3), standing still in Cathedral Ward, x2, ms after the flip (mean):

| | real FPS | present thread queue | GPU done | real frame complete |
|---|---|---|---|---|
| off | 34.6 | 0 | 21.7 | 23.0 |
| performance, flow 0.75, FP16, before | 30.4 | 0 | 22.5 | 30.6 |
| performance, flow 0.75, FP16, now | 30.2 | 0 | 22.5 | 30.8 |
| quality, flow 1.0, FP32, before | 28.0 | 5–7 frames | 183–222 | 235–274 |
| quality, flow 1.0, FP32, now | 27.8 | 0 | 45 | 61 |

What frame generation still adds is its own: the copy (~1.5 ms), the framegen on the GPU (5 ms in performance mode at flow 0.75 with FP16, 12 ms in the quality model at 1.0 with FP32), and the real frame shown after the generated one (at least one refresh); its GPU time also lowers the real frame rate (34.6 → 30 FPS there), and the framegen of frame N − 1 runs on the GPU before frame N.

## Pacing

Generated frames only look right when each is shown for one refresh. With frame generation on, libbbgpu asks the app for FIFO presentation whatever the VSync setting says, and the app picks the fastest display mode that is a whole multiple of FPS limit × multiplier (30 × 2, 30 × 4, 40 × 3 or 60 × 2: 120 Hz; 30 × 2 on a 60 Hz panel: 60 Hz), else the fastest one. A panel that runs at exactly the rate of the frames has no room to make up a missed refresh: the frames pile up in the app and the game waits for its buffers. When the panel is behind all the same, the presenter leaves the generated frame out instead of waiting. The presentation uses the multiplier plus four swapchain buffers.

### Live changes

The Frame generation menu writes `bbport/lsfg.state` (`multiplier=`, `flow=`, `performance=`, `fp16=`, `model=`; whole file, then a rename) next to `bbport.ini`; `run-bionic.sh` writes the same file at start from `bbport.ini` and names it in `BB_LSFG_STATE_FILE`. It is the one source of truth (`BB_LSFG_MULTIPLIER` and friends (`BB_LSFG_FP16` too) are only read when there is no state file, for harnesses). The presenter looks at it at most every 250 ms, between two frames, and applies a change there and then:

- The framegen fixes its flow scale, model, precision and generated-frame count when it starts, so every change of an on state is a new `Lsfg`: the old one waits for its last batch and the game device, destroys its context, buffers and runtime (`libbloodframe.so` stays loaded), the new one starts and makes its context with the next real frame (the first four frames only fill the history). Starting takes about as long as at launch (reading the shaders from Lossless.dll): the game pauses for that moment.
- Off: the same teardown, then normal presents.
- The swapchain buffers follow what runs (multiplier + 3, else 3) with a RESET and new BUFFERs, as for a resize.
- The presentation mode is FIFO while frame generation runs or VSync is on. The game tells the app with a `BB_PRESENT_MODE` message (protocol version 3); the app, going FIFO → newest-wins, shows the newest queued frame and releases the older ones unseen with their acquire fences.
- One log line per change: `LSFG: now x3, flow 0.75, performance 1` or `LSFG: off` (the reason follows from `LSFG: off (...)` when it cannot start: no Lossless.dll, FSR 3.1 frame generation on, ...).

The game's frame rate no longer depends on frame generation: hooks in the game's code (installed when it loads) give it each frame's real time at every FPS limit, 30 included, and the present thread limits the rate, so Lossless Scaling can be turned on and off live at any limit. With `BB_FRAME_HOOKS=0` (in `bionic-local.sh`) the old behaviour returns: at the 30 limit the delta-time patch loads only when frame generation is on at start.

## What Bloodframe changes from the fork (the bloodframe repository's commits after the fork's)

- the framegen's Vulkan instance comes from the entry point the game process gives (`volkInitializeCustom`), not volk's own loader (the process loads its driver directly: no Android loader, no layers).
- the shaders are read from the one Lossless.dll the host names, not from a search of Steam folders (that removes the fork's config-file dependency).
- the extractor hands out the dll's resources and the shader names (for the half-precision set, `android/bb_half.cpp` in the bloodframe repository).
- the framegen takes SPIR-V 1.0 modules unchanged (the half-precision modules are 1.0; the fork's compatibility check wanted 1.4 and up).
- the framegen device enables `shaderFloat16` only when the host asks and the GPU has it.

The fork's layer, adaptive scheduler and config parser are not built. `tools/android/build_lsfg.sh` and `tools/android/lsfg-patches` are the old glibc layer build, kept for reference.

## Not verified on a device

Verified on devices since: half precision runs on Turnip on the AYN Thor (Adreno 740) and the Oppo Find N5 (Adreno 830), and fixed the Find N5's ghosting (above); the 0.10.0 latency changes were measured on the Thor (section Latency). Still unverified: Adreno 6xx and Mali, the picture with FP16 on vs off side by side, and the FP32 SPIR-V set on a device at all (the translated DXBC FP32 path ghosted on Adreno 8xx; the new one runs only on the PC so far, where it builds and validates).
