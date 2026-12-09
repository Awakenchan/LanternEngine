# Pipeline compiles and the waits behind them

A pipeline first seen during play is compiled on the compile threads (`BB_ASYNC_PIPELINES`,
default on). With a cold NVIDIA cache a compile takes 100-300 ms; entering an area brings
20-90 at once. Pipelines known from the shader database are created at start (preload) and
come out of the driver cache (`<serial>.vkcache`) quickly.

## What a draw does with a pipeline still compiling

Before (0.9.10 beta 1) the draw recording thread (stage B of the draw pipe) waited for it when
it recorded the bind: every new pipeline stalled the frame by its compile time (user logs, RTX
5060: `2 compiles 594 ms` -> a 607 ms frame, `18 compiles 1110 ms` -> 1665 ms), and the GPU
command thread and the guest threads that waited for stage B (drains, see below) stalled with
it. Now (`Rasterizer::DrawRecord`, `HandleIfReady`):

- **Scene geometry is left out** while its pipeline compiles (`SkipUncompiledDraw`): draws with
  the scene depth (the G-buffer pass's, which was also the scene depth the frame before) that
  are not full-screen passes (more than 6 indices or instanced) - the draws the upscaler
  jitters. G-buffer, light volumes, forward/transparent draws and effects drawn with the scene
  depth. The frame draws these targets again from a clear, so the object is missing for the
  frames the compile takes (pop-in), nothing more. Everything else of the draw runs as before
  (targets, barriers, render pass, resources): only `vkCmdDraw` is not recorded. Never left
  out: draws the game measures (occlusion queries: a draw left out makes its query block read
  plainly visible, so nothing would be culled), indirect draws, compute dispatches, shadow maps, half-resolution effects,
  post-processing and UI (what they draw may be kept over frames or read as a whole), and
  draws during a frame capture. A pipeline's draws are left out for at most
  `BB_SKIP_UNCOMPILED_MS` (1000) from its first left-out draw; then they wait for it. "A few
  frames" at 120 FPS is 25-40 ms, below every compile measured, so the bound is in time.
  `BB_SKIP_UNCOMPILED=0`: never left out.
- **Everything else binds the pipeline on a recording thread** (`BindWhenCompiled`): the bind
  becomes a command of its own, and the recording thread that records it into the command
  buffer waits for the compile there. Stage B goes on with the next draws, so drains of the
  GPU command thread (and the guest threads behind them) do not wait for the compile. The
  frame itself still waits for it (its submission needs the command). `BB_LATE_PIPELINE_BIND=0`
  (or commands recorded on the calling thread: `BB_VK_RECORD_THREAD=0`, direct segments):
  stage B waits, as before.
- **A thread that must wait compiles the pipeline itself** when no compile thread has started
  it (`Pipeline::WaitReady`, `TakePipelineJob`): in a burst it was queued behind the other
  pipelines first. `BB_PIPELINE_TAKE=0`: waits for the compile threads.

An already compiled pipeline costs what it did: `HandleIfReady` is the load and branch
`Handle()` was. The draw command gained a branch on the recording thread (bind or not).

## Why not VK_EXT_graphics_pipeline_library

DXVK links pipelines from libraries compiled when the game creates its shaders, long before the
draws. Here (measured on the user's shader database, 855 graphics pipelines):

- Shaders reach the port at the draw that needs them: the guest binary is translated there.
  Libraries would be compiled at that draw too; only linking is fast.
- All stages of a pipeline share descriptor set 0 (one push descriptor set; the vertex stage's
  bindings follow the fragment stage's, and the vertex module is specialized on that offset).
  Libraries need identically defined layouts, so they are shared only between pipelines with
  the same stage modules: 780 distinct stage sets among the 855 pipelines (75, 9%, would reuse
  libraries). Separate sets per stage would end push descriptors for one of them: a descriptor
  set write per draw on the thread that limits the frame rate.
- NVIDIA compiles each library stage about as fully as in a pipeline: a draw would wait for
  the slower of the vertex and fragment libraries instead of both (perhaps 30-40% less), at
  about twice the compile work (libraries and the optimized pipeline after them).

The start line reports whether the device offers it (`graphics pipeline library offered (fast
linking)`) and whether `LANTERN_GPL_FAST_LINK=1` uses it (see below).

## Shaders from GX's creation (step 6, `LANTERN_GX_SHADER_STORE`)

### What bbhost does (E:\re-ref\bbhost-daea6d0)

- It hooks GX's four shader creators and hands the container and its size to the renderer
  (src/hle/gx_trace.cpp:164-167, 6100-6111, 6134-6137; container in rdx, size in ecx).
- `record_shader_created` (src/host/render.cpp:4666-4750) names a program by its footer hash, reads
  the stage from the `Shdr` type byte (1 vertex, 2 pixel, 4 compute; 5 and 6 also come through) and
  counts per creator. `note_first_translation` (render.cpp:4755 on) counts, at a program's first
  translation at a draw, whether its creation was seen and how many flips earlier.
- Compute shaders compile at creation, always, at the front of the workers' queue
  (render.cpp:4693-4698, 8957-8966; src/host/gpu.cpp:6820).
- Vertex and pixel shaders compile at creation only with pipeline libraries
  (render.cpp:4737-4749). Without them it keeps none: half the created shaders were never drawn,
  0.7 GiB at every start against 0.45 s of translations in a first session.
- What creation specializes on: the stage key a draw computes, filled from the container instead of
  the draw (render.cpp:5067-5086 `PsStageInputs`/`ps_stage_key`, 5246-5280 `vs_stage_key`; the
  precompile job `precompile_ps` at render.cpp:9513-9600). Registers from the `Shdr` block (rsrc1, rsrc2, input
  enables), flat inputs and the input map from the binary's semantics, image dimensions predicted
  from the program, sampler modes left at their default. A draw whose state matches the prediction
  hits the same cached stage; one that does not translates at the draw as before.

### The eboot (ours, Ghidra dump, addresses = bbhost's - 0x400000)

- All six shader creators (0x2166d00, 0x2166e10, 0x2166f20, 0x2167030, 0x21672d0, 0x21673e0) take
  (context, out, container, container bytes, two allocators) and copy a 0x120-0x150 byte object out.
- The builders (0x2177a40 for types 1, 5, 6; 0x2175280 pixel; 0x2172db0 compute) check `Shdr` at
  container + 0x24 and the type at + 0x2c. 0x26bb570 copies the code: from container + 0x34 + the
  word at + 0x3c, of (word at + 0x34) & 0x7fffff bytes plus 16 bytes per constant chunk, into memory
  aligned to 0x100, and keeps that address at object + 0x108. The register block is at object + 0x100,
  with the program address at + 8 (>> 8) and + 0xc (>> 40).
- So the draw's `params.hash` (the footer hash, regs_shader.h:249) and `params.Base()` are known at
  creation: the hash from the container's footer, the address from object + 0x108.

### What creation knows against our module key

Our stage module is `program_cache[hash]` plus a `StageSpecialization`: runtime info (draw state),
the bound sharps' formats, types and strides, the fetch shader and the first binding (the vertex
stage's bindings follow the fragment stage's). Creation knows the hash, the code, the container's
usage slots (which give the container path's resource layout, `ContainerInfo`) and the `Shdr`
registers. It does not know the sharps, the fetch shader, the other stage or the targets.

Decision, following bbhost: specialize only on what creation knows, predict the rest as bbhost
does, and let a draw that differs translate as today. No module is swapped live.

1. **6a, the store (this step).** Creations are read and kept by hash; the first translation of each
   program says whether GX made it earlier, at the same code address, and how far ahead. Counters
   only, off by default. With `BB_FRAME_STATS=1` the frame report prints a `GX shader store:` line.
   This is the measurement bbhost took before its precompile (the "created before" and flips-ahead
   counts).
2. **6b, compute at creation (`LANTERN_GX_COMPUTE_LIFT=1`, off by default; needs `LANTERN_LIFTER_CONTAINER=1` and the
   lifter on, else the start lists it as inactive).** The store hands each new compute program (its `Shdr` stage block
   and a copy of its code and footer) to one worker (`vk_pipeline_creation.cpp`). There the runtime info comes from the
   block's rsrc1, rsrc2 and thread counts through `FillCompute`, which `BuildRuntimeInfo` now uses for every dispatch
   too. The container path gives the layout (`ContainerInfo`). The flat table is filled with predicted sharps
   (`vk_pipeline_creation_rules.h`): buffers bound, unswizzled, stride 0, four floats when formatted; images 2D (2D
   array when arrayed) 8-bit unorm, depth images 32-bit float; samplers zero. `LiftContainer` then lifts it. At a
   program's first dispatch the GPU thread adopts the result as permutation 0 of `program_cache[hash]`. The module and
   its specialization both read the same predicted table, so they agree by construction, and the module goes through
   the same patch and effect steps as any other (`FinishModule`). Effect shaders are left to the dispatch. A dispatch
   whose specialization differs builds another permutation through the container path, as before. A program still
   lifting at its first dispatch translates there as before, and the finished lift is dropped. The `GX compute lift:`
   frame stats line counts each case. The lift is part of the GPU cache identity. Only the store's type alias and the
   sink registration carry `GxShaderStore::` and are dropped.
3. **6c, vertex and pixel.** Only after the store shows how many of the draws' first translations
   were created ahead, and only with per-stage layouts or pipeline libraries (bbhost compiles graphics
   stages at creation only with libraries). Until then the pipeline database warm-up stays the way
   graphics stages are made ahead.

The store's hooks are dropped from the GPU cache identity (`GxShaderStore::`, `engine/gx_shader_store`
in `gpu_cache_stream`), as they change no cached module. 6b changes what the cache holds and must not
use those names on lines that decide a module.

## The pipeline manifest (`LANTERN_PIPELINE_MANIFEST`) and fast link on a miss (`LANTERN_GPL_FAST_LINK`)

### What bbhost does (E:\re-ref\bbhost-daea6d0)

- `PipelineRecipe` (src/host/render.cpp:5590-5672) records every graphics pipeline a draw created as its
  inputs: the draw state, the targets' formats, the programs' words, image dimensions, sampler modes and the
  vertex input. The next start rebuilds each on the precompile workers, so a translator or driver change
  costs one background rebuild instead of a cold game.
- Bookkeeping per recipe: `uses` (starts whose draws took it), `last_run` and `order` (render.cpp:5657-5663).
  A recipe no draw took for `kRecipeIdleRuns` (16) starts is dropped; past `kRecipeMax` (16384) recipes or
  `kRecipeMaxBytes` (64 MiB) the least recently used go first (render.cpp:5606-5608, 5723-5725).
- Compute pipelines get their own `ComputeRecipe` (render.cpp:5733-5742).
- `PipelineManifest` (render.cpp:5743-5762) counts what the start built and what the draws took
  (`taken`, `not_ready`).
- Pipeline libraries with fast link are the default where the device offers them (render.cpp:4320-4334: only with per-stage set layouts,
  `g_set_layouts`, render.cpp:4316-4319; gpu.cpp:4316-4328), then an optimized relink replaces the fast-linked pipeline (render.cpp:8401,
  9088-9190).

### What we already had

Our cache already keeps the inputs, not only the built results:

- every shader permutation keeps its compile inputs beside its SPIR-V (`<pgm>_<perm>.bbs`,
  `shader_recompiler/native/capture.cpp` `StoreState`, on unless `BB_SHADER_STATES=0`);
- every pipeline keeps its key (`g_`/`c_` records, `RegisterPipelineData`, vk_pipeline_serialization.cpp);
- `PipelineCache::WarmUp` builds every recorded pipeline before the game starts, and when the compiler
  changes `bb-start` has `bb-shader-lab --recompile-cache` rebuild the SPIR-V from the states first
  (start/main.cpp, tests/shader_lab.cpp `RecompileCache`).

What was missing against bbhost is the bookkeeping: the cache only grows, every start builds everything
in it, and nothing says how much of what the start built a session's draws used.

### The manifest (`LANTERN_PIPELINE_MANIFEST=1`, off by default)

- `pipeline-manifest.txt` in the cache folder: per pipeline record the starts whose draws took it and the
  last one (`pipeline_manifest_rules.h`).
- At the start (`WarmUp`) each cached pipeline gets a record. One without a record (cached before the
  manifest, or by a start that ended before it saved) counts as taken by the last start. A pipeline no draw
  took for 16 starts is left out of the warm-up and its record is removed from the cache; past 16384
  records the least recently taken go first. A left-out pipeline compiles again at the draw that needs it
  and is recorded again.
- The first draw or dispatch that takes a pipeline in a start notes it (a flag per pipeline; a name is
  made once per pipeline per start). The file is written after every 64 new notes on its own thread and at
  shutdown (`PipelineCache::Sync`).
- Start line: `Pipeline manifest: start N; K cached pipelines kept, D left out ...`. With `BB_FRAME_STATS=1`:
  `Pipeline manifest: start N; draws took T of the K pipelines built at the start, M new in play`. That
  last line is the count bbhost's `taken` gives: how much of the warm-up a session uses.
- Each record also keeps its place in the order its start's draws first took the pipelines (file version 2;
  a version 1 file still reads, its records without a place), as bbhost's `order` (render.cpp:5655-5665).
- With the manifest on, the start still rebuilds every kept pipeline's state (programs, shader modules,
  layouts) before the game starts, but the driver's part goes to background threads (a quarter of the
  hardware threads, 2 to 16, `BB_BACKGROUND_PIPELINE_THREADS`, as bbhost's precompile workers,
  render.cpp:8809-8823), the last start's pipelines first in the order its draws took them, then older ones
  the most recent start first, then those without a record (bbhost render.cpp:5600-5611, 5743-5762). A draw
  that needs one still queued builds it itself (as for a compile thread's job); its draws in the meantime are
  handled as for any pipeline still compiling (`BB_SKIP_UNCOMPILED`, `BB_LATE_PIPELINE_BIND`). The crash
  guard (`warmup.running`) is kept by the background threads and removed after the last one.
  `Pipeline manifest: N cached pipelines go to T background threads ...` at the start, `... built in the
  background in S s` once done. A pipeline the driver refuses in the background has its record removed and
  stops the game as a refused pipeline in play does; the start with a damaged record keeps the blocking path.
- Our own variant: the state is rebuilt at the start, not on the workers as bbhost builds whole recipes,
  because the program cache and the selection state it fills are shared with the draws and not locked for
  a second writer; only the driver's creation (100-300 ms a pipeline with its cache cold) moves.

### Fast link on a miss (`LANTERN_GPL_FAST_LINK=1`, off by default)

- Only where the device offers `VK_EXT_graphics_pipeline_library` with `graphicsPipelineLibrary` and
  `graphicsPipelineLibraryFastLinking`; then it and `VK_KHR_pipeline_library` are enabled. Elsewhere the
  switch does nothing and the start line says the library is not used. AMD Polaris and Vega on Windows and
  older drivers have no library: unchanged.
- A pipeline first seen in play (the compile threads' job, not the warm-up) is split into the four
  libraries: vertex input, pre-rasterization, fragment shader, fragment output. Each part is kept by an
  exact byte description of all it reads (`pipeline_library_rules.h` `Describe`: the state structures
  field by field, the stages' modules, the full layout's definition, the rendering formats and the
  dynamic state list). A chain structure it does not know makes the pipeline undescribable, and it is
  built whole as before. The parts are linked without link-time optimization (fast link).
- Every library gets the whole dynamic state list (the specification requires a dynamic state to be
  dynamic in every library it applies to). The fragment and output parts both get the multisample state.
- Layouts are not created with independent sets: one push descriptor set is shared by both stages
  (see "Why not VK_EXT_graphics_pipeline_library"), so the specification requires identically defined
  layouts, and the layout definition is part of the pre-rasterization and fragment keys. A library is
  therefore reused only by a pipeline whose stages give the same set bindings.
- Libraries live for the session (8192 per part at most; past that a miss is built whole). The next
  start's warm-up builds the pipeline whole from its key.
- The optimized relink (`LANTERN_GPL_RELINK`, on with the fast link; bbhost render.cpp:4316-4333,
  8401, 9030-9190): libraries are made with `RETAIN_LINK_TIME_OPTIMIZATION_INFO`; after a fast link the
  same four libraries are linked again with `LINK_TIME_OPTIMIZATION` on a background thread, and the
  pipeline's handle becomes the relinked one once it is there (an atomic handle the draws read). The
  fast-linked pipeline stays alive with its pipeline object, so command buffers recorded with it keep it, as
  bbhost keeps it (`apply_relinks_locked`). A refused relink keeps the fast-linked one. Unlike bbhost the
  relink is queued at the link, not at the first draw: bbhost's relink takes constants from that draw
  (`queue_library_relink`, words 3 and strides), ours specializes nothing. A pipeline destroyed with its
  relink still queued drops it.
- A shader replaced by the debug hot reload drops the libraries from the lookup (their module handles may
  be reused).

### The census (with `BB_FRAME_STATS=1` or the switch)

Each pipeline new in play is described as above, whether or not the switch is on, and compared with
the parts of earlier new pipelines and of those the start built:

`Pipeline library: N pipelines new in play (U not describable), W built at the start; parts an earlier new
pipeline had: vertex input a, pre-rasterization b, fragment c, output d, all four e; with the start's too: ...`

This is the count the 9% figure above (stage sets) left open: how many library parts would really be
reused. With the switch, a second line gives the fast links, the libraries built and reused and the link
time, and a third the optimized relinks, their time, how many pipelines adopted one and how many the
driver refused. Not measured yet: it needs a play session with `BB_FRAME_STATS=1`.

## Waits behind the draw recording thread (write faults, drains)

`Stall: 335.8 ms frame; ... write faults 324.6 ms; GPU thread on CPU 328.1 ms (kernel 203.1
ms)`, and from a boss fight `image create 575 ms`, `image refresh 608.6 ms` with `write faults
605.1 ms`. Two different waits:

- **Guest threads** handle their write faults with locks (`OnWriteFault`, `assume_locks`
  false); they never drain. `TextureCache::InvalidateMemory` takes the texture cache's lock,
  which stage B holds through `FindImage` (image creation, page protection) and `UpdateImage`
  (`RefreshImage`: the upload): 0.5-0.6 s with memory short. Most faults are on buffer pages
  (the game rewriting constants and vertices) that no image watches. The texture cache now
  counts, per 4 KiB page, the tracked images that protect it (`WatchedPages`, kept with the
  page manager's watchers, readable without the lock); a fault on a page no image watches
  updates the buffer tracking only. Images learn of CPU writes through their own page
  protection alone, so this is what the lock gave them: an untracked image is already dirty,
  or new (dirty), or hash-checked (MaybeCpuDirty). `BB_FAULT_SKIP_TEXTURES=0`: the lock for
  every fault. A fault on a page an image watches still waits for the lock (unchanged), and
  a guest thread's fault on GPU-written data still needs the GPU thread for the readback.
- **The GPU command thread** (stage A) drains before it handles its own faults (stream order:
  the queued draws read the old bytes first; a readback records commands) and at many other
  points. It waited with `SwitchToThread` in a loop for as long as stage B took: a core burnt
  in the kernel while stage B (or a compile thread) needed it. Its waits (`Drain`,
  `WaitForPacket`, a full ring) now spin, yield for `BB_DRAIN_SPIN_US` (500), then sleep until
  stage B has run the packet they need (stage B checks after each packet whether stage A
  sleeps for it: a load and a branch). `BB_DRAIN_SLEEP=0`: spin and yield as before. The wait
  itself is as long as stage B's work: with compiles off stage B that is now mostly image
  creation and uploads (memory pressure).

## Statistics and log lines

At start:

    Pipelines: new ones compiled on 4 threads; draws of one still compiling: scene geometry left out for up to 1000 ms, other draws bind it on the recording threads (they wait for it) (BB_SKIP_UNCOMPILED, BB_LATE_PIPELINE_BIND); graphics pipeline library offered (fast linking), not used
    Waits: GPU command thread drains sleep after a spin (stage B wakes them); write faults on pages no image watches leave the texture cache alone (BB_DRAIN_SLEEP, BB_FAULT_SKIP_TEXTURES)

`BB_FRAME_STATS`, every 5 s when anything happened:

    Pipelines: 18 compiled in the background (2 by the thread that needed them); 340 draws of 12 pipelines left out while compiling; 6 draws/dispatches bound on the recording threads; 3 waits, 210.4 ms, longest 120.3 ms

and `(N/s slept)` in the `Draw pipe:` line. The `shader/pipeline compiles, ms` figure of
`Frame stats` still adds the waits (now on recording threads too) to the translation time.

## Risks

- Left-out scene draws: an object (or light volume, decal, particle) appears a few frames
  late the first time its pipeline is needed. A transparent layer whose pipeline is ready
  over an opaque one still compiling shows over the background for those frames.
- A recording thread waiting for a compile delays its segment, the submission and the guest's
  fences after it, as stage B's wait did; ordered tasks (guest copies, fence signals) queue
  behind it.
- `ReplaceShader` (shader patching from the debug UI) destroys pipelines at once; a late bind
  still queued for one would use it after that.

## Why pipelines were not compiled before play (0.9.37 beta 3, measured)

The pop-in above only happens for a pipeline the start did not build. Measured on the dev
install (`out\BloodbornePC`, RTX 5060) and the shipped catalog:

- **The shipped shader catalog was refused on every PC since 0.9.34 beta 9.9.** Its
  `profile.bin` is 64 bytes; beta 9.9 appended the engine's own compile switches to
  `Shader::Profile` (`uniform_dword_layout` ... `flatbuf_storage`, 72 bytes), and `--seed-cache`
  compared the whole file: `Shader catalog: made on another kind of GPU than this one; not used`,
  and bb-start wrote `catalog-1990-6261149.applied` with exit code 5, so it never tried again. Its
  specializations were also meta version 7 (beta 9.9 made it 8: `HwFragmentRuntimeInfo::
  depth_first`), which `ReadShaderMetaSpec` rejects. Every player started with an empty cache and
  compiled every pipeline of every area in play.
- **A profile change empties the cache, shader states included.** `PipelineCache::WarmUp` clears
  the folder when the profile differs (a new profile field, `BB_UBO_*`/`BB_EARLY_Z`, a driver or
  GPU change). The dev cache was emptied at 17:37 on 21 Oct; 331 pipeline keys were then written
  in play over the next five minutes (pop-in), and the catalog that should have refilled it was
  refused (above).
- **Geometry shaders could not be seeded.** A geometry shader and its copy shader carry the same
  footer hash (62 pairs in the game's bundles; `BinaryInfo::type` 5 and 6). The lab's code index
  kept the first program of a hash, so a GS could get its copy shader's code: the compiler crashed
  on it and the GS and its keys were left out (3 GS, 28 keys in a fresh seed).
- **Pipeline keys outlived their shaders.** A recompile that leaves a permutation out kept its
  keys: 22 of 387 keys in the dev cache and 80 of 567 in the catalog named a stage without a
  specialization (`Failed to open ... .meta` at every start, rejected by the warm-up). Worse, a
  later permutation of that program takes the freed number and the old key would join it to the
  old one's vertex inputs.
- In play on a seeded cache (the last dev session) only 2 pipelines were compiled and no draw was
  left out: what is in the cache is built at the start; what is missing is the catalog's coverage.

## Fixes (bb-shader-lab, bb-start, the catalog)

- `--seed-cache` compares only the GPU's part of the profile (the fields before
  `uniform_constant_buffers`). A catalog made with other compile switches is still checked
  permutation by permutation: `RecompileBatch` keeps one only if this compiler, with this cache's
  switches, specializes it the same. Version 7 catalog records are read as version 8 (the new field
  sat in padding the state carries alike).
- The code index keeps copy shaders (type 6) apart: `Code(hash, copy_shader)`.
- After every recompile (bb-start's, and the one after a seed) keys whose stages have no
  specialization are removed; the `Shader cache:` line counts them. `--export-catalog` exports only
  keys whose stages are all in the catalog and only states with their specialization.
- The seed summary counts `records of another engine` (a catalog an engine change made unreadable:
  it must be exported again), instead of skipping them silently.
- The catalog records the GPU vendor it was made on (`gpu.txt`, from the driver cache header beside
  the cache folder). On a first start (no cache folder yet, so no profile of this GPU) bb-start puts
  the catalog's `profile.bin` there when a display adapter has that vendor, so the first session
  is seeded too. A GPU of that vendor with another profile only loses the seeding time: the engine
  starts the cache again.
- The catalog lists its own files (`files.txt`): `--seed-cache` reads only those, so files of an
  older catalog an update left beside it are not mixed in (the updater copies over the install;
  it now replaces a catalog folder whole, as `build.ps1` does).
- The shipped catalog (`package-template\engine\shader-catalog\CUSA03173`) was made again: the old
  catalog seeded into the dev cache (127 permutations added, 544 there already, 15 left out), then
  exported: 732 states, 531 pipeline keys (was 725 / 567, of which 0 usable).

Seeded into an empty cache with this PC's profile (15 s):

| catalog | permutations kept | pipeline keys built at the start |
|---|---|---|
| shipped before (any engine since beta 9.9) | 0 | 0 |
| shipped before, with the fixed lab | 578 | 430 |
| new | 627 | 510 |

22 programs of the catalog are not in the game's shader bundles or the executable (another
file holds them); their 21 keys are not seeded.

## The catalog grown from a player's (0.9.37 beta 9)

The shipped catalog again, from the dev cache after a play session (113 pipelines compiled in play
in an area the old catalog did not cover) with a player's RTX 4060 catalog seeded in (303
permutations added, 556 keys), exported: 1104 states, 1085 keys (was 732 / 531). Seeded into an
empty cache with this PC's profile, then `--check-cache`:

| catalog | permutations kept | keys after the seed | built at the start |
|---|---|---|---|
| shipped in beta 8 | 627 | 510 | 431 |
| beta 9 | 937 | 960 | 806 |

What the start left out was nearly all one kind: keys made by engines up to beta 6, whose vertex
module was compiled beside another fragment shader (`a stage compiled after another fragment shader
(binding start)`: 77 in the old catalog, 150 in the new one). Such a pipeline was built once in play
on every PC the catalog seeded.

`bb-shader-lab --fix-keys <cache>` (run by every `--recompile-cache` and `--seed-cache`, so by
bb-start after a compiler change and at every seeding, in a child process) rewrites them: each
stage whose bindings do not start where the key's earlier stages end is given a permutation of its
program that does (the specialization's own comparison leaves the start out for a stage without
guest resources, so the start is compared as the warm-up does), compiled from its state when the
cache has none, and the key is written again under the name the engine gives it. Of the 150, 145
had such a permutation already and 5 were compiled; 79 keys turned out to be pipelines the cache
had under their right stages too. The catalog was exported again after it:

| catalog | keys after the seed | built at the start |
|---|---|---|
| shipped in beta 8 | 510 | 431 |
| beta 9, keys rewritten | 877 | 869 |

The 8 left are keys whose fragment shader reads the motion vectors their vertex shader does not
write.

## A catalog per GPU vendor (0.9.37 beta 9)

The catalogs: `engine\shader-catalog\<game>` (NVIDIA, as before) and
`engine\shader-catalog\amd\<game>`, made from a player's RX 7800 XT catalog (vendor 1002, device
747E): seeded into an empty cache with its own profile (the lab compiles on the CPU; no AMD GPU
needed), 929 permutations, 125 keys rewritten by `--fix-keys`, `--check-cache` 771 of 771 keys
built at the start, 0 layouts that do not match, then exported (942 states, 771 keys; the states
carry no game code). bb-start (`SeedGpuCache`) and the Linux start (`scripts/gpu_cache.py`) seed one
catalog per game: of the vendor the engine last ran that cache on (the driver cache beside it,
`<game>.vkcache`, "BPBC" with the vendor at 8), else on a first start of this PC's adapters NVIDIA
first, then AMD, then Intel, as the engine picks the faster GPU. A laptop with a Ryzen APU and an
RTX card must not get the AMD catalog's profile on its first start: the NVIDIA one would then be
marked applied to a cache the engine starts again. Intel has no catalog yet.

## Remaining (not done)

- **The catalog covers what the dev played.** Areas nobody captured still compile in play. Export
  the catalog again after playing new areas (or from testers' caches: `--seed-cache` merges a
  catalog into a cache, renumbering clashes, then `--export-catalog`).
- **Export the catalog again after every change of `ShaderMetaVersion`, `CaptureVersion` or the
  GPU part of `Shader::Profile`**: the seed line's `records of another engine` shows a stale one.
- **The warm-up waits for every cached pipeline.** Since 2026-10-22 the driver builds them on
  `BB_WARMUP_THREADS` threads (default the hardware threads less one, at most 8; 601 pipelines
  with the driver cache cold: 13.9 s on one thread, 3.1 s on 8; `native_shader_compiler.md`,
  "Compile speed and output quality"); their state is still rebuilt on the main thread. Letting
  the game start at once (draws of a pipeline not ready yet behave as in play) would hide the
  rest.
- **A profile change still empties the cache.** Keeping the states and keys and seeding them like
  a catalog would refill it at the next start.
- The catalog is seeded only into `<serial>`, not `<serial>-scene-curve` (BB_HDR_SCENE_CURVE=1):
  the lab's recompile does not turn the tone curve on for that folder.
- Seeding needs the GPU vendor's catalog: AMD and Intel players get none until a catalog is made
  on such a GPU.

## Sharing catalogs between players (launcher, 0.9.37 beta 4)

Settings › Shader catalog: "Export catalog" writes this cache as a catalog (`bb-shader-lab
--export-catalog`, zipped: `CUSA03173/` with states, specializations, keys, `profile.bin`,
`gpu.txt`, `files.txt`; no game code). "Add catalog" merges a catalog into the cache
(`--seed-cache` with the game folder and `engine\out\eboot.elf`), so several players' catalogs
add up and any engine version that reads them can use them; it needs a cache the engine has
started once (its `profile.bin`) and a GPU of the same kind. A zip of an older launcher (a whole
cache with `engine.txt`) still replaces the cache as before (`ShaderCacheShare.Import`).

To grow the shipped catalog from players' files: seed each into a copy of the dev cache
(`--seed-cache`), then `--export-catalog` the result into
`package-template\engine\shader-catalog\CUSA03173` (replace the folder whole).

## Players' CPU and GPU under-used (0.9.37 beta 3 logs, fixed in the launcher for beta 4)

An i7-10700F with an RTX 4060 Ti held 46-69 FPS with the CPU at 32% and the GPU at 30%: one thread
bound, not the hardware. His log against the dev's: 9,230 protect calls/s (141k pages/s) and
1,800 write faults/s against ~170 protects/s, because the launcher's defaults switched off half of
the engine's own speedups (`GameEnvironment`: `BB_GPU_THREAD_PRIORITY=0`, `BB_SLEEP_SPIN_US=600`,
`BB_PRECISE_PACING=0` unless their experimental toggles were on) and the dev ran with the PC memory
model (`BB_GUEST_IN_PLACE=1`), native draw calls (`BB_NATIVE_CALLS=1`), hot pages, fast loading
and the native shader compiler. Beta 4's launcher makes that set the default
(`LauncherSettings.PerfDefaults`, switched once over older files by `perf_defaults_b4`; every one
stays a toggle in Graphics › Experimental engine features, and safe mode turns them off).
The catalog seeds a legacy-compiler cache as fully as a native one (510 pipelines each).
OptiScaler's compatibility mode sends every submission from one thread while its frame generation
is on: players capped by it should try without OptiScaler's frame generation.
