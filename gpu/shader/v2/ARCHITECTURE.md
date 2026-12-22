# Shader translator v2 — module map

`gpu/shader/v2/` is the second GCN -> SPIR-V translator. Its entry point is
`GcnV2::Translate` (`pipeline.h`), which runs decode, control-flow structuring, SSA IR, memory
lowering, resource/motion analysis and SPIR-V generation as one chain. The shadow/verification
modes and the runtime adapter call the same function, so a program validated in the shadow is the
program the game binds.

The old translator (`gpu/shader/recompiler.*`, `frontend/`, `ir/`, `spirv/`) is still the
reference path; v2 is selected per stage by the renderer under `BB_SHADER_V2`.

## Pipeline order

```text
guest code words
  -> decode/     opcode table, encodings, literals, formats
  -> cfg/        basic blocks, exec mask, dominators, natural loops, SCC, structure tree
  -> ir/         SSA values with an explicit uniform (SGPR/wave) or varying (VGPR) class
  -> mem/        buffer, image, shared and export memory lowering
  -> plan/       resources, formats, sampler edits, motion plan, upscale hints
  -> spirv/      Vulkan SPIR-V generation and validation
```

`Translation` (`pipeline.h`) carries every intermediate result plus module metadata
(`bindless`, `table`, `uses_flat_ud`, `upscale`, `motion`) that the renderer keeps in its
pipeline key. `ok` is only true when the final module validated.

## decode/

A table-driven decoder for the GCN ISA. `decode/table.cpp` dispatches on the encoding;
`vop*.cpp`, `sop_alu*.cpp`, `sop_flow.cpp`, `smem.cpp`, `mimg*.cpp`, `ds.cpp`, `exp.cpp`,
`vintrp.cpp`, `dpp.cpp`, `sdwa.cpp` and `literal.cpp` decode the instruction classes.
`format.cpp`/`format.h` map `V#` data formats. Decoding is version-independent and produces
typed operands; no Vulkan concepts appear here.

## cfg/

Builds the control-flow graph and the structured tree the IR is built from. `exec.cpp` tracks
the wave's exec mask and divergence, `dominators.cpp` builds the dominator tree,
`loops.cpp`/`natural_loops.cpp`/`scc.cpp` find loops and strongly connected components, and
`structure*.cpp` turns them into a reducible tree. `state_machine.cpp` is the fallback for
irreducible flow: a block is lowered as one state-machine case. `verify.cpp` checks the tree.

## ir/

An SSA IR with one `Block` per leaf of the structured tree. Every value is uniform or varying;
`VarKind` distinguishes SGPR, VGPR, VCC, EXEC, SCC and M0, and 64-bit operands span two adjacent
variables (`program.h`). `build.cpp` emits instructions, `phi.cpp` places phis at joins,
`dominance.cpp` computes dominance frontiers, `order.cpp` schedules, and `interp.cpp` handles
interpolation. `dump.cpp` prints the IR for diffing.

## mem/

Lowers memory operations: guest buffers (`buffer.cpp`), images (`image.cpp`), shared memory
(`shared.cpp`), exports (`export.cpp`), dispatch IDs (`dispatch.cpp`) and scalar/operand
details. The chosen memory model is recorded in the plan, because the renderer must bind the
same resources the module was built against.

## plan/

Resource and draw-state analysis that the renderer consumes:

- `plan.h` lists descriptors, formats and the memory model; `build.cpp` fills it.
- `formats.cpp` resolves `V#` formats through the caller's fetcher; a program whose format is
  unavailable is refused, never compiled with a guess.
- `sampler_edits.h` records sampler state changes the module performs.
- `motion_plan.h` describes uniform/varying motion reads: camera, bone palette, per-instance
  matrices, procedural offsets. The upscaler's object motion and `BB_V2_INSTANCE_MOTION` use it.
- `upscale_hints.*` classifies the program's role in a frame for the temporal upscaler and the
  smart mip bias.
- `trace.*`/`stats.cpp` are diagnostics.

## spirv/

SPIR-V 1.3 generation. `spirv_generate.cpp` drives the passes; `spirv_alu.cpp`,
`spirv_atomic.cpp`, `spirv_buffer_format.cpp`, `spirv_control.cpp`, `spirv_export_map.cpp`,
`spirv_gds.cpp`, `spirv_interface.cpp`, `spirv_memory.cpp`, `spirv_motion.cpp`,
`spirv_resource.cpp`, `spirv_state_machine.cpp`, `spirv_tess.cpp` and `spirv_value.cpp`
emit the instruction classes. `spirv_inject.cpp` emits mod injections. `validate.cpp` runs
SPIRV-Tools in a Vulkan 1.1 environment when built with it.

## Gate and injections

- `slice.cpp` is the program-only slice used by the ABI adapter's gate: it accepts programs whose
  translated form needs only the user-data block, with the interpolation and export forms the
  emitter models.
- `inject.cpp`/`inject_eval.cpp` implement the mod expression language: a small GLSL-like DSL
  over the final clip position, `vertex_pos`, a mod `vec4` array and a seconds clock. Injections
  exist only under `BB_SHADER_V2=on`.

## Invariants

- A module is a pure function of the guest words plus the key inputs (stage, exports, formats,
  float modes, subgroup size, bindless/table flags, injection). Changing any of them requires a
  new module key; the renderer's pipeline key carries them.
- `Translate` never mutates the renderer; it returns a value. The renderer decides whether to
  bind, verify or drop the module.
- The shadow mode must call the same `Translate` with the same arguments as the runtime adapter.

## Environment toggles

| Toggle | Effect |
|---|---|
| `BB_SHADER_V2=on` | v2 as the renderer (the verify/shadow modes were removed) |
| `BB_V2_BINDLESS`, `BB_V2_TABLE` | descriptor shapes the module is generated for |
| `BB_V2_INSTANCE_MOTION` | instanced object history by per-instance matrix hash |
| `BB_V2_MOTION_LOG` | log the first instanced draws with a v2 motion plan |
