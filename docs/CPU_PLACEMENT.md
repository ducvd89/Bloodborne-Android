# Which cores each thread runs on

From the Metaphor port (`gpu/shim/bbport_place.h`, `bbport_place.cpp`). A phone chip with small, middle and fast cores gives
each group one clock, set by its busiest core. Left to the system, the drawing thread wanders over the middle cores and keeps
all of them near their top clock. On a Snapdragon 8 Gen 2 (AYN Thor: cores 0-2 at 2.0 GHz, 3-6 at 2.8, 7 at 3.2):

| Threads | Cores |
|---|---|
| `bb:DrawRec` (drawing) | the fast one, or a middle one when the system needs the fast one |
| the game's main and render threads, `shadPS4:GpuComm`, `bb:VkRecorder*` | middle |
| the workers a frame waits for (`GXWorker`, `CSChrThread`, `CSClothThread`, `SpClothVertexUpdate`, `HavokWorkerThread`, `FD4JobWorker`), `bb:DrawPrep*` | middle |
| sound, files, network, logging, showing the picture | small, middle |
| everything else (loading, shader compiling, copies) | small, middle |

The groups are read from each core's top clock; a chip without all three kinds is left as it was. Android and the Thor's
performance service give threads all cores again while the game plays: the busy threads put themselves back, and `bb:Place`
looks at all of them every four seconds.

- `cpu_place` in `bbport.ini` (Graphics settings, under the CPU cores): `on` (default), `off`, or to compare `jobs_wide`,
  `helpers_small`, `no_fast`, `fast_only` (see `bbport_place.h`). `BB_CPU_PLACE` overrides. On a PC the default is off.
- Always within the cores chosen in `thor_cpus`. `BB_GPUCOMM_CPUS` still pins the command thread by hand.
- The log says `Placement: drawing on cores ...` once, and once a minute how often threads had to be put back.
- The app starts the game only once Android has the app on its fast cores (`CpuGroup.java`, 8 s at most): the game keeps the
  group of the thread that starts it. The log says `Cores: started in Android's group ...`.

Measured in Metaphor on the Thor: less CPU time by hand-placing (about 355 to 325 %), and with the final rules no stutter but
no visible gain in frame rate either. In Bloodborne on the Thor (2.5.3): about 4-5 °C
cooler, read from the device's own second-screen overlay while playing; that build also has the changes of the next section,
so the share of each is not known. CPU time and frame rate have not been compared.

Tests: `tests/test_place.cpp` (`place-test`), `tests/android-cpu-group/run.sh`.

# Work that was for nothing

Also from the Metaphor port, on by default everywhere:

- `bb:window` looked for window events every 2 ms, about 430 wake-ups a second in Metaphor. Android's window has none: the
  thread now ends once the window is made.
- The drawing thread woke the command thread after every packet while that one waited for a later packet: it looked, and slept
  again. Sampled on the Thor in Metaphor, about 20 % of the drawing thread's samples. Now only the packet that is waited for
  wakes it (`vk_progress_event.h`; `BB_DRAW_PIPE_WAKE=every`: as before).
- The sets of changed register blocks were walked and merged bit by bit (libc++'s `std::bitset`), about 30 % of the command
  thread's samples there. Now word by word (`amdgpu/block_set.h`), and blocks are compared four words at a time.

The shares are Metaphor's; **the gain of these alone is not measured, in either game.** Test: `tests/test_cpu_paths.cpp` (`cpu-paths-test`).
