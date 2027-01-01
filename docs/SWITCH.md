# re:Blue for Nintendo Switch (experimental)

A homebrew build of re:Blue for Switch consoles running custom firmware
(Atmosphère + Homebrew Menu). The recompiled game runs natively on the console:
re:Blue's own renderer draws through plume on deko3d, the Switch's own graphics
API (Vulkan on Mesa NVK is still built in, `bd_switch_backend`). **Experimental:
playable, with rough edges.** Players: see [INSTALL-SWITCH.md](INSTALL-SWITCH.md).

Branch: `reblueNX`. Everything Switch-specific is listed in
[How the port works](#how-the-port-works).

## What you need

- A Switch with Atmosphère and the Homebrew Menu, an exFAT microSD card with
  ~15 GB free.
- The game folder of a **re:Blue PC install** (the one the PC installer copies
  out of your three discs: `default.xex`, `pack\`, `movie\`, `map\`, `snd_*`).
  The Switch has no installer.
- To build: Windows with **Docker Desktop** (WSL 2 backend), ~20 GB of disk for
  the images and the build, and enough memory for Docker (~1.5 GB per compile
  job; lower the jobs with `-Jobs 4` if it runs out).

## Building

1. Check out the `reblueNX` branch. The submodules, the SDK's third-party
   sources and the game inputs are fetched by the build itself.
2. Run **`run-switch-build.bat`** (double-click). It uses the folder `..\game`
   next to the repository; pass another as the first argument:
   `run-switch-build.bat D:\Games\reblue\game`.
3. Progress and errors go to `switch-build.log`. The result is copied to
   `..\SD-card\switch\reblue\reblue.nro` (and `out\switch\`).

The first run is long: it builds the host image, fetches the SDK's
third-party sources, recompiles `default.xex` and compiles everything. Later
runs only redo what changed.

`tools\switch\build-switch.ps1` takes options:

| Option | Effect |
|---|---|
| `-Game <folder>` | the game folder (default `..\game`) |
| `-Jobs N` | parallel compile jobs (default: all CPUs) |
| `-Clean` | rebuild the host tools, codegen and the Switch build from scratch |
| `-BuildType RelWithDebInfo` | symbols in the `.elf` |
| `-SwitchImage <image>` | Switch toolchain image (default `lo-switch-dev` if present, else `ghcr.io/autorunhq/switch-dev:2026.10.05`) |

### The two stages

| Stage | Image | Script | Does |
|---|---|---|---|
| 1. host | `reblue-switch-host` (`tools/switch/Dockerfile.host`, Ubuntu 24.04 + Clang 19), built on first use | `tools/switch/host-stage.sh` | submodules and patches; SDK third-party sources; `assets/` from the game folder (`default.xex` and the 152 shaders out of `pack\!necessity.ipk`); the host SDK; **codegen** (`generated/`); **XenosRecomp** (`out/switch-host/shader_cache.cpp`) |
| 2. Switch | `lo-switch-dev` / `switch-dev` (devkitA64, libnx, mesa-switch NVK) | `tools/switch/build-switch.sh` | cross-compiles the SDK, plume and re:Blue, links NVK statically, packs `reblue.nro` |

Nothing made from the game is committed: `assets/`, `generated/` (except
`rexglue.cmake`) and `out/` are git-ignored.

### Compile check without devkitPro (Linux)

`cmake/toolchains/switch-check.cmake` compiles the Switch code paths with
Ubuntu's `g++-14-aarch64-linux-gnu` and the libnx headers, without linking
(newlib differences are not caught). It needs the host stage's outputs.

```sh
git clone --depth 1 https://github.com/switchbrew/libnx /tmp/libnx
cmake -S . -B out/switch-check -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/switch-check.cmake \
      -DREBLUE_SWITCH_CHECK_LIBNX=/tmp/libnx -DCMAKE_BUILD_TYPE=Release
cmake --build out/switch-check --target reblue_common -- -k 0
```

## SD card layout

```
sdmc:/switch/reblue/
    reblue.nro
    game/            the game folder of the PC install (default.xex, pack/, movie/, ...)
    profiles/        created on first start: settings (reblue.toml), saves
    logs/            created on first start
    cache/           created on first start
```

## Starting

Start the Homebrew Menu through **title takeover** (hold **R** while starting
any installed game) and pick re:Blue. Not from the Album: the applet mode does
not have the memory. A forwarder must use the **39-bit address space**.

## Logs and crashes

`sdmc:/switch/reblue/logs/` has the runtime log. A crash writes a block with the
faulting offset (`reblue.elf+0x...`) and the code addresses on the stack;
resolve them against the `reblue.elf` of the same build:

```sh
aarch64-none-elf-addr2line -fCe out/switch/reblue.elf 0x1234
```

The SDK also writes `stderr`/abort reports beside the NRO (nfsmw-nx's
`switch_crash_hooks.c`).

## How the port works

| Area | Switch implementation |
|---|---|
| Runtime | ReXGlue SDK nightly-20261002 (the one re:Blue v1.3.1 uses) merged with nfsmw-nx's Horizon layer, vendored in `thirdparty/rexglue-sdk` (`README.reblue.md` there): guest memory window and mirrors, exceptions, threads, fibers, clocks, audio (audren), input (HID), the libnx window, NRO packaging |
| Toolchain | devkitA64 GCC, libnx (`cmake/toolchains/switch-devkitA64.cmake`, from nfsmw-nx); re:Blue's Switch settings in `cmake/switch.cmake` |
| Code generation | host `rexglue codegen` in stage 1; the cross build uses `generated/` as is (`generated/rexglue.cmake`) |
| Graphics | re:Blue's renderer on plume Vulkan, Mesa NVK linked statically, `VK_NN_vi_surface` on the default `NWindow` (`tools/switch/patches/plume-switch.patch`, `volk-switch.patch`, from the Lost Odyssey port) |
| GPU memory | one VMA, the SDK's (3.3.0, built into its UI library); plume skips its own copy on Switch and uses the SDK's header. Everything links into one image with `--allow-multiple-definition` (needed for NVK's Rust libraries), so a second VMA of another version would be merged silently and break at run time |
| Duplicate symbols | the link allows multiple definitions and keeps the first, silently. Checked: SDK export stubs are weak on Switch (the game's own D3D/XAPI code wins); stb_image is compiled once (the SDK's) |
| Game shaders | the SPIR-V cache XenosRecomp makes on the host; there is no shader compiler on the console |
| Paths | the NRO's folder is the install root: `game/` beside it is used as a portable install (`reblue_app.cpp`, `core/app_root.cpp`) |
| Dialogs | the system error applet; no file dialogs (`platform/switch/dialogs_switch.cpp`) |
| Language | the console's system language (`platform/os_language.cpp`) |
| Exit | the applet exit, not `_Exit` (`core/threading.cpp`) |
| Not on Switch | installer, updater and content downloads, D3D12, Tracy, mouse and keyboard, file dialogs |

## Performance

What the build does already:

- **Direct calls.** The host stage runs `tools/switch/direct_calls.py` on the
  recompiled code: calls to game functions that have no hook go straight to
  `__imp__NAME`, which the compiler can inline (a call to the hookable weak
  alias cannot be). Every run re-checks the hooks, so a hook added later gets
  its plain calls back. `-NoDirectCalls` turns it off.
- **Localized copies of the hottest game functions.** The host stage also runs
  `tools/switch/localize.py`, which writes a copy of every function listed in
  `src/platform/switch/hot/localized.txt` (picked from Draw Thread profiles)
  into `generated/hot/localized.inc`: the same statements as the recompiled
  function, but with the context registers it uses in C++ locals and guest
  memory accessed without `volatile` (`src/platform/switch/hot_natives.cpp`).
  The recompiled code keeps every register in the `PPCContext` and GCC
  reloads them around each guest store; the hottest loop of
  `bdSceneNodeDrawSingle`, a 24-word fill, went from 10 instructions per word
  (two context loads and a store among them) to 4. A copy writes back before a call or return
  only the registers it changed, and reloads after a call only those it reads
  again (a dataflow over the function's statements); loops get a compiler
  barrier at their head. `tools/switch/localize_check.py` runs both versions
  of every listed function on the build machine from random registers and
  memory, with stub callees that record the register file at every call, and
  compares calls, registers and memory. `bd_cpu_natives = false` runs the
  recompiled originals; the log says `[hot] localized copies: on`.
- **LTO** (`run-switch-build.bat -Lto`): link-time optimisation of the game code
  and re:Blue (not the SDK). Faster code, a much slower link, and about 16 GB of
  RAM for Docker (Docker Desktop, Settings, Resources).

- **Handheld GPU profile.** At start re:Blue asks the system for the official
  460.8 MHz handheld GPU profile (memory stays at 1331.2 MHz); the default is
  307.2 MHz. `bd_switch_gpu_mhz` (0, 384 or 460) changes it; docked is never
  touched.
- **960x540 in handheld mode.** The game renders at 960x540 and the frame is
  scaled to the screen. `bd_switch_handheld_height` = 720 or 0 renders at the
  full 1280x720. Docked renders at the display size. The views BD sizes from
  its 1280x720 design canvas (the field's depth-of-field view, event views)
  are scaled down with it; on the PC they are only ever scaled up.
- **Native movies.** The cutscene movies (`.sfd`: MPEG-1 720p video and ADX
  audio) are decoded on a host thread with FFmpeg's MPEG-1 decoder, NEON
  included (`src/engine/movie/`). The game's own CRI player still reads the
  file, plays the audio and keeps the timing; only its slice decoding, which
  took more than a whole core, is skipped, and each frame buffer is filled
  from FFmpeg right before the game copies it into its textures. The first
  frame of every movie is decoded both ways and compared before skipping
  starts; the log says `native movie: ... matches the game's` and, at the
  end, how many frames came from FFmpeg. Any mismatch or failure leaves that
  movie to the game's decoder. `bd_native_movies = false` turns it off.
- **Shader constants in uniform buffers.** On the PC's Vulkan path the game
  shaders read their constants (lights, fog, texture and sampler indices, the
  boolean switches) through device addresses in push constants: a memory load
  per read, 146 of them per pixel in `bd_normal_ps`, the shader that took half
  of the GPU time. On the Switch they are the same cbuffers as on D3D12, bound
  as dynamic uniform buffers in descriptor set 5 (vertex b0, pixel b1, shared
  b2), which NVK keeps in the Maxwell constant banks, as Lost Odyssey Recomp
  does. `tools/switch/patches/xenosrecomp-switch.patch` (the host stage builds
  XenosRecomp with `REBLUE_SPIRV_UBO`), `plume-switch.patch`
  (`setGraphicsDescriptorSetDynamic`), and `src/gpu/constant_buffers.cpp`.
  `bd_switch_ubo_constants` (on by default) picks it; the NRO carries both
  SPIR-V caches, so `false` goes back to device addresses. Delete
  `cache/vulkan_pipelines.bin` when switching it. The device addresses are
  pushed in both modes: re:Blue's own substitute shaders (`hlsl/`) read
  through them. `rex_stderr.log` gets `[ubo]` lines (descriptor sets made,
  the first binds, every bind that fails). Measured in the field at 460 MHz:
  `bd_normal_ps` 29.5 -> 17.6 ms, GPU 60 -> 40 ms per frame.
- **Smaller constant uploads.** XenosRecomp records how much of the 4 KiB
  float constant block each shader reads (`g_shaderCacheFloatConstantBytes`);
  only that part is byte-swapped (NEON) into the upload, and a clean block is
  re-uploaded only when the next shader reads further. Most pixel shaders read
  under 1 KiB; vertex shaders with indexed arrays read all of it.
- **Lookup caches.** The guest resource registry and the vertex/index buffer
  struct map answer hits from a lock-free direct-mapped cache
  (`gpu/lookup_cache.h`, a seqlock per slot) that every change to the map
  updates for its own key, instead of a mutex and a hash probe per draw.
- **Shadow gathers.** The sun-shadow receivers (`bd_normal_ps` and the other
  lit shaders) do six bilinear shadow compares per pixel; each read its 2x2
  footprint with four loads. `shadowCmp2D` (`xenosrecomp-switch.patch`,
  `shader_common.h`) reads it with one gather at the footprint's center, and
  falls back to the clamped loads only where the footprint leaves the map.
- **Sun shadow map reuse.** `bd_shadow_update_interval` (default 1, off) draws the
  sun shadow map every Nth frame and reuses it in between, with the light
  matrix it was drawn with (`engine/shadow_cache.cpp`). The shadow pass is
  about 3000 of the 4000 draws of a busy field frame. Static shadows stay put;
  shadows of moving things trail by up to N-1 frames. A camera cut or a new
  scene draws it at once. 1 draws it every frame. The game log gets a
  `[shadow] sun map drawn .. reused ..` line every 10 s.
- **Small far shadow casters.** `bd_shadow_min_pixels` (default 4) leaves out
  of the sun shadow map every caster whose bounding sphere looks smaller than
  that many pixels across from the camera: grass, bushes and posts in the
  distance, which `bd_shadow_distance` 2.0 brings into the map by the
  hundreds. Big casters keep their shadows at any distance. The `[shadow]
  casters` log line counts them.
- **Water reflections reused.** `bd_reflection_update_interval` (default 2)
  draws the plane reflections (the water's, 320x180) every Nth frame and reuses
  them with the mirror matrix they were drawn with (`engine/reflection_cache.cpp`);
  in water areas that pass drew 1400-1500 objects a frame. Objects smaller than
  `bd_reflection_min_pixels` (default 3) in the reflection texture are left out
  of it. The game log gets a `[reflection]` line every 10 s.
- **Zcull and depth compression** (`bd_deko3d_zcull`, `bd_deko3d_depth_compression`,
  both on): the GPU drops blocks of hidden pixels before shading them, and depth
  targets are compressed. The Zcull invalidate after copies only runs for copies
  into a depth target (it lacked braces, as renut-nx found in the same code).
- **Constant dirty marks.** `D3DDevice_Set*ShaderConstantF` marks the block
  dirty without the renderer lock once it is already dirty.
- **Pipeline cache.** `cache/vulkan_pipelines.bin` beside the NRO keeps every
  Vulkan pipeline built so far (each one costs ~60 ms to build on NVK). The
  first run builds them, later runs read them. Delete the file to start over.

### Render thread plan

In the slow scenes the game's Draw Thread is busy all the time, and close to
half of that is the renderer recording the draws (shader constants, the shared
texture/sampler block, bindings, framebuffers). The plan moves the recording to
a thread of its own, so the game prepares the next draws while the previous
ones are recorded on another core.

1. **Guest reads at the draw** (done). Everything a draw reads of guest memory
   is captured when the game issues it: the render state registers and BD's
   render state cache, the float constants that may have changed, the fetch
   (sampler) and bool constants, the render pass id (`CaptureGuestDrawState`,
   `CaptureDeltaConstants`). Recording reads only the capture.
2. **The queue** (`gpu/render_queue.cpp`). The D3D calls that set the draw
   state (targets, viewport, shaders, vertex declaration, textures, streams,
   indices, alpha test), the draws, clears, resolves, occlusion queries and the
   2D canvas drain are records: run at once inline, or copied into a ring for
   the render thread. A draw's record carries its capture and its UP vertices.
   Every other D3D call (resource creation, locks, releases, Present) first
   waits until the queue is empty, so it finds the renderer as it would have
   inline. `bd_render_thread` (default **on**) picks the mode at start-up; it
   needs the in-place constants. The calls are batched per thread and sent on
   every 16 draws; resource release and surface creation do not wait. Threaded, the log gets a `[render-queue]` line
   every 10 s: records per frame and how often and how long the game waited.
3. **On by default** (done): on the console route, 27.4 fps median and 15.8
   in the worst 10% against 27.3 / 14.4 before, with the Draw Thread at 14.5
   µs of CPU a draw against 17.4. Next: Present queued too, so a frame's
   recording can overlap the next frame's game work.
4. **Draw-path work.** Threaded, the D3D float constant setters send the
   registers they wrote to the render thread at once (`ConstantsWritten`), so
   a draw only re-reads the few registers the engine writes without a setter
   (the capture was the largest renderer cost left on the Draw Thread).

The game code itself: `engine/fast_math.cpp` runs `bdSinCos` (~8% of the Main
Thread in slow scenes) as native code with the recompiled function's
arithmetic. On its first call it compares itself with the recompiled function
over 80000 angles, bit for bit, and stays off if any result differs (the
stderr log says which). `bd_native_sincos = false` turns it off.
`engine/anim_curve.cpp` does the same for the animation curve key search
(`sub_8272EB40`, a linear scan over a curve's keys, ~13% of the Main Thread):
its first 50000 calls also run the recompiled function and compare every
register and word it leaves; it stays off on any difference
(`bd_native_anim_curve`). The interpolation between the two keys
(`sub_8272EC00`, a cubic Hermite segment) is native the same way, checked
the same way (`bd_native_anim_interp`).

The localized copies cover every guest function with samples in the console
profiles (843 functions, as katamari-nx does with its machine copies): the
hand-picked hot list, then a bulk batch of every other sampled function that
no hook or SDK native replaces and that is more than a 12-instruction leaf.
Each one passed `tools/switch/localize_check.py` (the copies that differed on
any random run, or never completed one, stay recompiled). After a batch like
this the PGO profile should be recorded again: copies made after it have no
counts. `bd_cpu_natives_off` runs chosen copies as the
recompiled originals without a new build: function names, a batch (`fifth`)
or positions in one (`fifth:0-374`), comma-separated; halving the range finds
a copy that misbehaves in a few launches. `bd_cpu_natives_trace = true`
writes each copy's first call to stderr (`[hot] first call: name
batch:position`): after a crash, only the copies listed can be the cause.

GPU, 2026-11-05/06: in the slowest field scenes (15-18 fps, GPU 55-64 ms a
frame) `bd_toon_ps` took ~25 ms over ~2000 draws of ~40 pixels and ~290
vertices each (the pass timer's pixel and vertex counters); drawn flat grey
(`bd_debug_flat_ps`) it still took 9.5 of its 14.5 us per draw, so two thirds
are vertex and triangle work. `make_dk_shaders.py` now drops the vertex
outputs no fragment shader reads (XenosRecomp writes all 18 interpolants, the
pixel shaders read texcoords 0..7 and the two colours, centroid, at most): 8
of the toon vertex shader's 18, 448 over the vertex shaders. Same picture.
(The first version missed the colours' `centroid in` and the screen was
black.)

The fifth batch keeps the recompiled code's volatile guest accesses (its
batch line in `localized.txt` says `volatile`): with plain accesses it
corrupted data on the console (shaders at startup, the title menu, loading a
save), with volatile ones it runs the whole test route. Its copies still keep
the registers in locals. The first four batches, which ran for weeks with
plain accesses, keep them. `REBLUE_HOT_VOLATILE=1` makes every copy volatile
(a diagnostic build).

The localized copies (`tools/switch/localize.py`) store `stvlx`/`stvrx` with
one call each instead of the recompiled byte loop (a store and a bound check
per byte): 248 of them in the hot functions, 80 in
`CharaVO__BuildBoneMatrices` alone, ~20% of `bdSceneNodeDrawSingle`.

Flush-mode skip (`bd_cpu_flush_skip`, default on), 2026-11-07. The
recompiled code runs vector float math with FPCR.FZ set and scalar math with
it clear, writing FPCR at every switch, and on the A57 an `msr fpcr` drains
the pipeline. In the CPU-bound windows of the busy castle street (18-26 fps,
GPU 26-45 ms) the Main Thread was 80% busy, 11% of its samples on those
writes: `sub_82278EC0` (a sphere test, 8.6% of the thread) does a vector
subtract and a dot product between scalar code, four writes for ~40
instructions. FZ only changes a result through a denormal (read as zero; a
result below 2^-126 before rounding becomes zero), so `localize.py` rewrites
vector sequences of at most four float operations between two switches into
the checked operations of `src/platform/switch/hot_flush_skip.h`: they run
with FZ clear and note every input, intermediate (the products and pair sums
of a dot product) and result in 0 < |x| <= 2^-126; any one makes that
statement switch FZ on and compute again (inputs and result through empty
asm, so GCC neither reuses the first result nor moves it past the write).
A sequence that ends in a jump instead of the switch back is taken when
every path from there meets a flush-mode call (they test the mode they find)
before any float work, call or return. GCC compiles the game code with its
default contraction, fusing a multiply into the add or subtract it feeds; a
checked multiply could not fuse, so a multiply whose result may reach an add
or subtract (and the add or subtract) stays as it was: a first version
without this rule changed results by one ulp in `localize_check.py` on
AArch64. 73 sequences in 40 of the 843 copies; `localize_check.py` (now `--static --exec qemu-aarch64-static` for an
AArch64 run) finds the copies equal to the originals; on QEMU 39 million random operations, biased to
denormals and the 2^-126 boundary, matched the FZ results bit for bit.
`bd_cpu_flush_skip = false` writes FPCR as before.

### Profile-guided optimisation

GCC can optimise the game code and re:Blue's from what actually runs: hot paths
inlined and laid out together, cold code kept small. Three steps:

1. **Instrumented NRO:** `run-switch-build.bat -Pgo generate` (build folder
   `out\switch-pgo-gen`). Copy that `reblue.nro` to the SD card and play: the
   areas that are slow, battles, menus, a cutscene. It runs slower than the
   normal build. Every minute and when the game closes it writes its counts to
   `sdmc:/switch/reblue/pgo/reblue_pgo_<N>.stream` (one file per session;
   the game log says `[pgo] instrumented build: N objects counted`).
2. **Merge:** copy the `pgo` folder from the SD card to `pgo-streams\` in the
   repository and run `run-switch-build.bat -PgoMerge`. It writes one `.gcda`
   per object into `pgo\` (`tools/switch/pgo-merge.sh`, then
   `tools/switch/pgo_summary.py`, which fills in the summary the stream format
   leaves at zero). Merge on the PC that built the instrumented NRO; an older
   profile is moved to `pgo.old.<date>`.
3. **Optimised NRO:** `run-switch-build.bat -Pgo use -Lto` (build folder
   `out\switch-pgo-use`; LTO needs ~16 GB of RAM for Docker, leave `-Lto` out
   without it). Functions changed since the profile lose their counts, so take a
   new profile after large changes.

Both `pgo\` and `pgo-streams\` are git-ignored.

How to measure on the console:

- The game log (`logs/`) gets a `[frames]` line every 10 s: fps, mean and worst
  frame time, and per frame the time waiting for the GPU, in the swapchain, in
  the frame limiter and the rest (CPU). Frames over 33/50/100 ms are counted.
- `[gpu-passes]` lines, every 10 s: GPU time per frame from timestamps, and
  the passes that cost the most, named by their render target (size and
  format), with how often each runs per frame.
- `[gpu-shaders]` lines, every 10 s: one frame in 8 is timed per shader (a
  timestamp at every change of shaders between draws), and the pixel shaders
  that cost the most GPU time per frame are listed by their shader cache hash
  (the file name in the HLSL dump, `reblue_shader_hlsl_dump`), with draws per
  frame, the main vertex shader and the render target.
- `logs/rex/rex_perfil.log` (the SDK profiler) has CPU per thread every 10 s.
  For where each thread spends its time, create an empty file
  `sdmc:/switch/reblue/logs/rex/perfil_pilas.flag`: the profiler then samples
  the stacks every 1 ms (the game runs a little slower while it does). Keep the
  matching `reblue.elf` to read the addresses.

Since 2026-12-30 `-Lto` and `-Pgo` also reach plume and the SDK's libraries
(FFmpeg takes the profile only); `-NoOptLibs` leaves them out as before. The
files kept out of LTO are listed in the top-level `CMakeLists.txt`; the SDK's
UI library and Xenos plugin take the profile only (their Vulkan functions have
the names of plume's volk variables, and the LTO link refuses that).

## Known gaps

- Boots to the first frames on a console; not played further yet.
- Shift-JIS conversion: newlib has no iconv, so non-ASCII text in guest debug
  prints and in mod rows added to game tables becomes `?`.
- Performance work still open: PGO, function ordering, patched NVK.

2026-11-09 sessions (further into the game). Crackling: the audio output got
no data from the game in 5855 and 11643 requests (12 in the castle runs), all
in windows where one game XThread, the audio effect thread, was at 80-95% of
a core (`sub_8267F4D8`, 256-sample blocks, 60% of it). Its eleven functions
are the sixth batch of localized copies (volatile; `localize_check.py` equal on
AArch64, 40 runs each). Crash in the cutscene `ev213_00.sfd`: the game
presented the same movie buffer frame after frame, `SfdVideo::ByDecodeIndex`
waited 100 ms for a picture that had left the queue, and while a caller
waited the decoder had no limit: the heap went from 1.8 to 3 GB in 30 s and
an allocation threw `std::bad_alloc`. Now the last picture handed out is
kept for a repeat, a picture FFmpeg is more than 8 stream positions past
returns at once, and the queue never holds more than 26 frames.
2026-11-10 run: ev213_00.sfd played to the end but 1176 of its 4636 frames
had no picture from FFmpeg; with the slices skipped the game's frame buffer
still held an older picture, shown again. Any missing picture now hands the
movie back to the game's decoder (correct from its next I picture, at most
half a second), with the queue's state in the warning to find the cause.
Crackling: 830 audio requests without data in 29 minutes (5855 and 11643
before the sixth batch), all in 4 windows where the effect thread was still
at 75-92%: what is left there is its delay-line reads (dependent loads).
2026-11-10, second run: the fallback named the cause. ev213_00.sfd asked for
picture 87 after 88 (held 88..98): the game goes back to the previous
picture, which had left the queue. The pictures handed out or passed over
lately (10) are now kept for that. The fallback to the game's decoder made
the rest of the cutscene stutter (CPU 40-66 ms a frame). Crackling with
audio_maxqframes = 32 too: 1361 requests without data, all in 30 s where the
effect thread sat at 93% of a core, so a longer queue cannot cover it. The
sixth batch is now plain (15 KB instead of 17.7 KB for sub_8267F4D8: the
delay-line reads can overlap).
2026-11-10, third run: with recent pictures kept, ev213_00.sfd showed every
picture it asked for (0 not ready), and jumped back and forth: the game asks
for an earlier picture in display order after a later one. Playback is now
forward only (the newest picture shown stays), and the end-of-movie line
counts those requests. Crackling unchanged with plain copies (effect thread
still 88-94%): it shared the time slices with Main and Draw at 0x3B; its
thread (entry 0x8268A410, `switch_guest_sound_entries`) now gets the sound
thread's priority, 0x3A.

Audio engine threads (`bd_audio_engine_threads`, default 2 on the Switch),
2026-11-10. The `[hot-time]` line showed what the crackling after loading is:
up to 1880 reverb calls a second (ten instances, 440 us each for a 5 ms
block, ~1800 instructions a sample), 83% of a core, on a thread at 94% with a
fourth of the CPU free. Two attempts to shorten the reverb's sample loop
(frame and filter words kept in locals; pointers computed instead of
reloaded) were exact but no shorter once compiled, and are not in the tree.
The thread is the worker of the Xbox 360 XAudio2 library linked into the
game, and that library is multi-threaded by design: one worker per hardware
thread in its processor mask, all taking voices from the same per-stage
queues (`sub_8268A7A0`, `sub_82689D88`, `sub_82689A00`); the game asks for
one. `src/engine/audio_threads.cpp` adds a hardware thread to the mask where
the library decodes it (`sub_82688DD8`), so its sizes and its thread
creation agree; the second worker (entry `0x8268A4D8`) gets the sound
priority too. `bd_audio_engine_threads = 0` is the game's own setting.

Seventh and eighth batches (every sampled function copied, 4d7deaf),
2026-11-11: reverted. With a new PGO profile the castle street was no faster
(16.4-18.2 fps, CPU 49-57 ms a frame, against 16.3-21.7 and 48-55 in test1),
and after a warp the colours were wrong and the field map crashed in
`n_sub_8224C060` (a null source pointer reaching memcpy), although every copy
had passed `localize_check.py`. Copying the long tail costs correctness for no
measurable speed; the hot copies are the ones that pay.

Slowest windows, 2026-11-12: in the castle street at 16-18 fps the GPU takes
~60 ms a frame (46 ms in the 960x536 scene pass, ~4600 draws), so the GPU
sets the frame time there; the Main Thread waits 32% of the time for the
Draw Thread and 16% for a GPU fence in Present, which is why CPU-side copies
changed nothing in those windows. plume's deko3d descriptor sets advanced the
descriptor epoch on every `setTexture`/`setSampler`, even one writing the
bytes the slot already held, and each advance makes the next draw of every
command list invalidate the GPU's descriptor and shader caches. A write of
the same bytes (compared with a cached copy of each slot; the descriptor
blocks are CPU-uncached) no longer advances it. `[deko3d] descriptors per
frame` reports the writes, the skipped same-byte writes and the
invalidations recorded.

Ruled out for the castle street's GPU time (2026-11-12): descriptor
invalidations (0-5 descriptor writes a frame), the in-place constants
(`bd_deko3d_delta_constants = false`, a new block per draw: the same 61 ms at
~4600 draws), mid-frame submits (one per frame), GPU-uncached buffers (all
GPU-cached) and unused vertex outputs (the toon VS writes 10, its PS reads 7).
The scene pass costs ~10 us a draw. banjo-nx's two barrier options are now
settings, off by default: `bd_deko3d_merge_barriers`,
`bd_deko3d_lean_barriers`. `bd_deko3d_diag` (bits, measuring only, the picture
is wrong) takes GPU work out: 1 the draws, 2 the pixels (one-pixel scissor),
4 the fragment barriers' waits.
Runs A and D (2026-11-12, castle street, still with a new constant block per
draw): merged + lean barriers took the fragment barriers from 80 to 46 a
frame and the GPU time stayed 61.3 ms at ~4650 draws, so the barriers are not
the cost. The diag experiments left the screen black, so they now run every
other `[gpu-passes]` window (the line says which).

## Four-core mode (2026-11-12, from renut-nx / banjo-nx, originally NetherSX2_nx)

Ported from ChanseyIsTheBest's renut-nx base (`sdk/src/core/threading_switch.cpp`,
`docs/four-core-mode.md`), which took it from NetherSX2_nx's 4-core support
(NaGaa95, MIT). An application gets cores 0-2; a forwarder whose NPDM grants
CPU ids 0-3 gets all four. The game then keeps cores 0-2 for its own threads
and puts background threads on core 3, each pinned there alone:

- the audio output thread (0x2A) and the Audio Worker (0x2B); the XMA Decoder
  with `switch_system_core_xma`;
- the first `switch_system_core_mixer` of the game's XAudio engine threads
  (`switch_guest_sound_entries`) at `switch_system_core_mixer_priority`
  (0x2D). Default 0: the reverb can take most of a core and the system keeps
  about half of core 3 (renut-nx's first run stuttered with core 3 full);
- the deko3d shader compile thread (`switch_system_core_compiles`).

`__wrap_svcSetThreadCoreMask` takes core 3 out of every mask of more than one
core, so libnx's new threads (which get the process's whole mask) stay on
0-2. `switch_system_core` 0 turns it off, 2 also lets the game's threads onto
core 3.

Getting the cores: the game writes the four-core NPDM (renut-nx's
`tools/forwarder`, NetherSX2_nx's `hbl.json` with a 39-bit address space) to
`sdmc:/atmosphere/contents/<id>/exefs/main.npdm` when it runs under a Sphaira
forwarder of its own NRO (the id Sphaira derives from the NRO's path) or
under `switch_forwarder_program_id`; Atmosphere's ExeFS replacement applies
it at the next launch. Under any other id (title takeover) nothing is
written. The log's `Switch: process cores ...` line says what happened;
`rex_perfil.log` shows `system core 3: idle N%` every 10 s.

GPU cost experiments, castle street (2026-11-12, every other 10 s window):
experiment 1 (draws not sent, their state still is): GPU 2-3 ms a frame
against 57-59 off, so the state commands cost nothing by themselves;
experiment 2 (one-pixel scissor): 29-36 ms against 58-60, the 960x536 scene
pass 46.4 -> 27.3 ms, so ~19 ms is pixel work and ~27 ms vertex and
primitive work for ~4000 draws. With the GPU's work gone the frame still
took 50-53 ms: the CPU is right behind the GPU in these windows. Experiment
8 (every draw cut to one triangle) tells a fixed cost per draw from the
vertices. Four-core mode on the same runs: process cores 0xF, core 3 idle
54-67% with the audio output, the Audio Worker and the compiles on it.

Experiment 8 (2026-11-12, every draw cut to one triangle): GPU 9-10 ms a
frame against 59 off, the scene pass 3-4 ms against 47: the cost is the
draws' vertex and triangle work itself, not a fixed cost per draw. An older
per-shader profile of a crowd scene (`bd_gpu_profile = 2`): the toon shader
1567 draws, 445 K vertices and 45 K pixels a frame in 21.5 ms; 62% of those
draws shade no pixel (hidden or off screen) and carry 54% of the vertices.
The toon vertex shader compiles (PC uam, flags 431) to 251 instructions, 39
registers, no scratch: ~1 ms of shader work for those vertices, so the
~48 ns a vertex is spent elsewhere in the vertex path. Not found yet.

## Plain-memory build (2026-11-12, opt-in)

`run-switch-build.bat ... -PlainMemory` (`PLAIN_MEMORY=1`) runs
`tools/switch/plain_memory.py` after the localized copies: the generated
REX_LOAD/REX_STORE macros without `volatile`, a compiler barrier at each of
the 24,900 loop headers and around each of the 32,559 FPSCR statements. Our
own implementation of the renut-nx family's codegen step (their tools are
GPL-3.0; masseffect-nx measured +15-20% fps with it). Every build first takes
the changes back out, so a build without the switch is the generator's code.
On one generated file (reblue_recomp.49.cpp, GCC -O2 AArch64) it gives 0.8%
fewer instructions: a modest gain expected, and the fifth batch's corruption
with plain copies was never explained, so it stays an A/B build with its own
PGO profile.

## In-place copies (2026-11-12, opt-in)

`run-switch-build.bat ... -InPlace` (`IN_PLACE=1`, CMake
`REBLUE_HOT_IN_PLACE`): each localized copy is the game function itself, with
no on/off check in front of it, so the original is unreferenced and the LTO
link drops it. The renut-nx base's guide (`hand-and-machine-optimising-guide.md`,
"hooked vs in place") ships this form: on SASRT it measured -2% process CPU,
-4% on the game thread, 4 MB less NRO. The keys `bd_cpu_natives` and
`bd_cpu_natives_off` do not apply to it (the startup `[hot]` line says
"in place"); the default hooked form keeps them for finding a copy that
misbehaves. Each form needs its own PGO profile. The same copies run in both,
so the picture is the same.

Four-core mode and a hang (2026-11-12): with `switch_system_core_mixer = 1`
an in-place PGO-generate build froze at a warp (no crash report; the log
stops after the warp's texture flush); the same NRO with
`switch_system_core = 0` warped normally. On core 3 the shader compile
thread ran at the 0x3B it inherits and an XAudio engine thread at 0x2D, which
the reverb keeps busy after a load: the compiles could not run. The compile
thread now gets 0x2C on the system core (above the engine threads, below the
audio output and the Audio Worker). `switch_system_core_mixer` stays 0 by
default.

In place + four-core, usual route (2026-11-12, its own PGO profile, mixer
threads on 0-2): the warp is fine; median 28.4 fps (test1 28.5); in the
castle street's slowest windows the Draw Thread at 73-77% (test1 80-87%) and
the Main Thread at 67-73% (69-73%), core 3 at least 55% idle, but the same
16.6-18.4 fps: the GPU takes 54-60 ms a frame there. Experiment 16 (vertex
buffers at stride 0) tells the vertex shaders from the vertex data reads and
the triangles.

Experiment 16 (2026-11-12, castle street): GPU 20-29 ms a frame against
54-61 off, scene pass 13-22 against 37-47: with experiment 2, roughly 19 ms
of pixel work, 13 ms of vertex reads and triangles and 13 ms of vertex
shading in the scene pass. Per shader (the 2026-11-06 crowd profile) the toon
draws spend ~48 ns a vertex, the shadow map's ~13. The toon vertex shaders
(PC uam, flags 431): `bd_toon_vs_norm` 282 instructions (96 MOV), the skinned
`bd_toon_vs_env` 725 (50 LDC: 19 bone rows read as
`mix(0, exMatrix[min(i, 195)], i < 196)`, with 14 SSY/SYNC pairs). With the
bone reads at element 0 it is 598 and has no LDC or SYNC. Experiment 32 does
that in every vertex shader (each pipeline gets both vertex shaders, the
changed one bound in the windows the experiment is on; the first version
changed the whole run and the game could not be played to the castle
street), to measure what the divergent constant reads cost on the console.

Experiment 32 (2026-11-12, castle street, every other window): GPU 59.8 and
59.5 ms a frame with the bone reads at element 0, 58.9 without, ~4600 draws
each: the divergent bone reads are not the vertex cost.

## Dynamic resolution with FSR 1 (2026-11-12, opt-in)

`bd_switch_dynamic_resolution = true` (handheld only): the render height moves
between `bd_switch_dynamic_low_height` (432) and `bd_switch_handheld_height`
(540) in steps of 36 lines (540, 504, 468, 432; the 16:9 widths stay whole).
The pass timer gives each frame's GPU time (needs `bd_gpu_profile` >= 1, the
default); a moving average over `bd_switch_dynamic_gpu_ms` (33.3) for a second
steps down, the next step up predicted (the GPU time scaled by the pixel
ratio) under 95% of it for 2 s steps up, and changes are at least 2 s apart.
The new size goes through `Output::Recompute`, and the game's render targets
are rebuilt in `bdCreateRenderTargetTextures`, which the game calls every
frame from `bdFrameSubmitAndDebugHUD`: the path a window resize takes on the
PC, not used live on the Switch before. `bd_switch_dynamic_test_s = N`
alternates the two ends every N seconds whatever the load, to test that path.
The log says `[dynres] render height A -> B`.

The present pass scales with AMD FidelityFX Super Resolution 1's EASU
(`fsr_easu_ps.hlsl`, ported from ffx_fsr1.h 1.0.2, MIT) instead of bilinear
filtering when `bd_switch_fsr` says so: 0 never, 1 while dynamic resolution
is on (default), 2 whenever the image is smaller than the screen. On the PC
uam it compiles to 557 instructions and 66 registers (12 TLD4), against 90 for
the bilinear present: an estimated 3-4 ms a frame at 1280x720 on the
console, to be measured (the `present` row of `[gpu-passes]`).

First console run (2026-11-13, `bd_switch_dynamic_test_s = 10`): 12 height
changes, no crash; the FSR present took 5.6-5.8 ms a frame (the bilinear one
~0.9), and the screen blinked at each change. Now: FSR only below
`bd_switch_handheld_height` (`bd_switch_fsr` 1; at 540 the present is the
bilinear one as before), with FSR the height jumps straight between the two
ends (an intermediate step saves ~2.5 ms, less than FSR costs), the step-up
prediction leaves FSR's ~4.8 ms out, and after a size change the present
keeps the last image on screen for two frames.

The two-frame hold crashed the console at the first change (castle street):
it returned after the swapchain acquire, so the acquired image was never
presented and deko3d aborted in dkQueueAcquireImage once none was left. The
hold (and the "no drawable RT" skip) now come before the acquire.

Second run (2026-11-13): no crash; at a change one frame showed the picture
shrunk into the top-left corner (the frame the game draws at the new render
rect into the old 960x536 targets, rebuilt a frame later). The hold now starts
at the render rect change (Output::Generation) and lasts until the present
source has the new size (at most 6 frames), then two more.

Third run (bd_switch_fsr 0): the shrunk frame was still there, at several
changes. The render rect was changed from pass_timer's frame collection, in
the middle of the game's frame, so a frame was drawn at the new size into the
old targets whatever the present did. The change is now only requested there
(Output::RequestRecompute) and applied at the start of the
bdCreateRenderTargetTextures hook, right before the targets are rebuilt.
At 432 without FSR the castle street measured GPU 38-54 ms, 18-24 fps, with
the game's CPU work at 40-50 ms a frame.

Castle street CPU profile (ebf3a20, 8 windows): the Main Thread runs ~89%,
about half of its samples in character animation: n_bdAnimKeyframeSample 21%
(flat, no single hot loop), bdSinCos 12% (already native; call volume, three
calls per Euler rotation), n_sub_8272EED0 8.5% (the curve key search inlined),
n_bdAnimBoneEvaluate 5%. The Draw Thread waits for the Main Thread ~35% of
its time; our render thread is idle ~60%.

The native key search (engine/anim_curve.cpp, sub_8272EB40) never ran in the
Switch build: sub_8272EB40 was listed in localized.txt without "hooked", so the
copy's own hook took the symbol (stderr never printed the "[anim-curve] native
key search" line). Now listed "hooked" and the native calls the copy through
REBLUE_HOT_CALL, as sub_8272EC00 does.

Fourth run (c5cd76d): the shrunk frame still showed at the changes. Likely
cause: bdCreateRenderTargetTextures gets the size to give its render target
list (f1/f2) from the guest dims before our rebuild writes the new ones, so on
the change call the list stayed at the old size for a frame. When f1/f2 equal
the old render size at a change they are now given the new one, and a log line
says what the game asked for.

The c5cd76d run's log showed the real cause: "back buffer ->" came 130-220 ms
after "engine surfaces rebuilt". The back buffer was resized only at the end of
a presented frame (SyncBackBufferSizeLocked), and the present's hold skipped
the frames while it had the old size, so it was not resized until the hold gave
up after six frames and showed a frame drawn at the new size into the old back
buffer. The rebuild in the bdCreateRenderTargetTextures hook now resizes the
back buffer too (Video::SyncBackBufferSize).

Lost Odyssey's port (LostOdysseyRecomp/gpu/dynamic_resolution.h) does it on the
host side: the game keeps its 1280x720 view and the renderer sizes its own
targets from a frame plan taken at a frame boundary, so the game never sees a
change. re:Blue's output resolution changes the game's own surfaces instead.

Dynamic resolution shelved (2026-11-13, off by default): the shrunk frame
survived the back buffer and target list fixes, and every change became a
212 ms frame. Lost Odyssey's host-side form is the alternative if it comes back.

Vertex counters (2026-11-13): the vertex formats are the game's own (16-bit,
packed normals, no expansion to 32-bit floats), so the vertex cost is not
oversized data. A "[deko3d] vertices per frame" line now gives the vertices
the draws ask for and the per-vertex bytes at those (before the post-transform
cache), to size the geometry the castle street draws.

2026-11-14: switch_system_core_mixer is ignored (stderr says so). A guest
XAudio engine thread on the system core froze the console twice (the warp, and
the save dialog in dg17_01): guest code spins there waiting for a game thread
that is waiting on a system service of that core. [gpu-vs] (bd_gpu_profile 2)
sums the [gpu-shaders] rows by vertex shader. bdSinCos's hot path reads one
pointer instead of three function-local statics.

Castle street by vertex shader (2026-11-14, bd_gpu_profile 2, stock clocks):
bd_toon_vs_env (the skinned characters) 550 Kvtx and 27 ms a frame with only
~30 Kpx of pixels, bd_mirror_vs_norm 300 Kvtx / 16 ms (with 1.9 Mpx), the
shadow pass (bd_shadownull_vs_env/norm) 360 Kvtx / 4.6 ms. The toon pass costs
~4x the shadow pass per vertex for the same skinning. uam stats: the toon
vertex shader used 54 registers. bd_deko3d_fold_vs_masks (on): the pipeline's
vertex declaration masks (the byte-swap masks and the sign-extended texture
coordinate mask, SharedConstants_raw[18][0], [19][0..3], [20][0..1]) are
written into the vertex shader as literals; the draws read the same values, so
the picture is the same. All 56 game vertex shaders compile that way (uam,
flags 431); bd_toon_vs_env 54 -> 41 registers, bd_mirror_vs_env 56 -> 37,
bd_shadownull_vs_env 35 -> 26, code 10-25% smaller. The variants compile on
the console the first time each shader/declaration pair is drawn and are kept
in the DKSH cache.

Castle street, the old GPU cost experiments by pass (main 960x536 pass ~44 ms
with them off): no draws 0.8 ms; one primitive a draw 3-4 ms (the per-draw
cost); no pixels -14/15 ms; stride 0 (no vertex data, degenerate triangles, so
no pixels either) -22/25 ms, so vertex fetch ~8-10 ms; bone reads at element 0
no change. That leaves ~15-20 ms of vertex shading, mostly bd_toon_vs_env.
The pipeline list shows bd_toon pipelines with colour writes off: the game
draws the crowd depth only first, then in colour, both with the full character
vertex shader. bd_deko3d_depth_only_vs (on): a depth-only pipeline (no colour
write, no alpha to coverage, alpha test off, no gl_FragDepth; every pack pixel
shader's one discard is the alpha test) gets its vertex shader without the
output statements, and every vertex shader is compiled with
"invariant gl_Position" so both passes give the same depth. uam (flags 431):
all 56 vertex shaders compile both ways; bd_toon_vs_env position-only 5120
bytes of code and 23 registers (full, invariant: 8192 / 40).

bd_deko3d_depth_only_vs measured (2026-11-15, castle street, second run):
bd_toon_vs_env 46.6-49.4 ns a vertex (with mask folding alone 45-47), GPU
52-59 ms a frame as before. No gain, and the invariant position is a risk for
nothing, so it is off by default. The toon row's time is attributed by
timestamps at shader changes, so part of it may be earlier draws' pixel work
still in flight; shader-level changes to it have given ~5% at most.

renut-nx's docs/deko3d-shader-optimisations.md, against our pack (2026-11-15):
we already run uam's codegen passes (flags 431: PRMT, global offset fold, shift
distribution, interpolation cache, DomCSE, uniform joins; not 16, which hung
on one shader). Their GLSL passes target their recompiler's text (many ?:
selects, render-scale divisors, storage-buffer bone rows); ours has almost no
?: but ~50 ifs per shader, XenosRecomp's predication. ifmerge (2.29) fits:
tools/switch/deko3d/glsl_ifmerge.py (our own) merges runs of ifs on the same
condition variable at build time. 3818 merges in the 142 game shaders, all
compile; code -7.9 %, registers down in 57 shaders, up in 1;
bd_toon_vs_env 8192 -> 6912 bytes of code (15 + 15 bone-weight ifs in a row),
bd_shadownull_vs_env 35 -> 31 registers, bd_normal_ps (buildings) 65 -> 63.
The heavy pixel shaders use 63-65 registers.

uam flag 16 (CompileBest) tried on the build machine (2026-11-15, after
ifmerge): of the 86 pixel shaders only 5 get fewer registers and none of the
heavy ones (bd_normal_ps, bd_toon_ps, the 320x180 pass: 63-64 registers either
way), vertex shaders unchanged. Not worth the console hang risk: flags stay 431.
Castle street with ifmerge: bd_toon_vs_env 34-37 ns a vertex (45-47 before),
GPU 44-50 ms, 19.5-22 fps in the busiest windows (17-18 before); Main and Draw
Thread each busy ~28-29 ms a frame.

Bone rows (2026-11-15): XenosRecomp reads skinning's bone rows with a range
check and a four-way select each (mix(vec4(0.0), exMatrix[min(i, 195)],
bvec4(i < 196))); 267 reads in 15 vertex shaders. exMatrix (offset 960, 196
rows) ends exactly at the 4 KiB block's end, and with bd_deko3d_delta_constants
the block is bound with exactly 4096 bytes, so row 196 reads as zero, which is
what the check gives. tools/switch/deko3d/glsl_bonerow.py writes those reads as
REBLUE_ROW (the same code by default: same compiled size in all 15) and plume
defines REBLUE_BONE_ROW_ZERO (bd_deko3d_bone_row_zero, on with the delta
constants). uam, folded masks + ifmerge: bd_toon_vs_env 5888 -> 5120 bytes,
bd_shadownull_vs_env 4352 -> 3584, all 15 smaller.

## What limits the frame rate, re-evaluated (2026-11-15, 1.3.6 code)

From one run's rex_perfil.log and game log, per 10 s window:

| Scene | fps | frame | GPU | Main Thread busy | Draw Thread busy |
|---|---|---|---|---|---|
| Castle main street, worst windows | 19-21 | 49-53 ms | 42-48 ms | 80-85 % | 90-93 % |
| Rest of the castle town | 24-27 | 37-41 ms | 22-27 ms | 96-100 % | 51-88 % |
| A later area | 26 | 38-40 ms | 28-29 ms | 87 % | 76 % |

So only the worst street is GPU-bound (and the Draw Thread is saturated there
too); everywhere else under 30 fps the Main Thread is the limit, ~70 % of it
animation (bdAnimKeyframeSample 35 % self, the curve key search 12 %, its
callees). The two threads' waits for each other are blocking waits
(svcWaitProcessWideKeyAtomic), not spins. bdMainGameStep is: scene update, a
wait for the Draw Thread's frame, the draw lists, the submit; bdRenderStep: a
wait for the submit, the render.

Changes from this pass (none touches the picture):

- **Render queue hand-off** (gpu/render_queue.cpp). The Draw Thread spent
  ~10-12 % of its samples handing work to the render thread: a batch was sent
  every 16 draws and woke the render thread each time (~290 a frame) with the
  signal sent under the wake lock, so the waker's unlock became a system call
  (svcArbitrateUnlock 4-6 %); and every batch was copied into the ring (the
  constants copied twice). Now: the signal after the lock is released, a batch
  every 64 draws, and the batch travels as a pooled buffer the render thread
  hands back (no second copy; the bytes outstanding are bounded like the ring
  was).
- **Key search** (engine/anim_curve.cpp, sub_8272EB40). Curves of 8 keys or
  more are bisected: the scan stops at the first key with
  float(time - key time * scale) under the epsilon, which never increases
  along key times that never decrease (checked once per key array, 16-bit
  compares). Host test against the linear scan: 3,000,000 random curves
  (sorted and not, negative scales, NaN times, times on a key), no difference.
  The hooks themselves are now a test and a call; the start-up comparison with
  the game's code (and its 2.8 KB context copy) moved to a cold function. The
  stderr line now also gives the average keys per curve and where the time
  fell, to judge the bisection.
- **Sleep** (core/threading.cpp). The game's Sleep(ms) ended in a 1.5 ms spin
  whose "pause" is a yield system call on the Switch: the two ADX threads made
  180,000-440,000 yields a second at the game threads' priority. On the Switch
  it is now one timer sleep (bd_sleep_spin = true restores the spin).
- **Owed flush-mode switches** (tools/switch/localize.py). See the comment at
  FLUSH_SKIP_MAX. 10 copies changed, bdAnimKeyframeSample among them (11
  checked statements, its three vector sequences): its six FPCR writes a call
  were ~15 % of its samples. localize_check.py on AArch64 (qemu), 300 runs each,
  now also comparing the float mode handed to every callee and to the caller:
  the 10 changed copies behave as before the change.
  Found on the way, not caused by it and still open: sub_82279250's copy
  differs from the original in 7 of 300 runs (f13 and a stack word), with the
  flush skip off as well. (Closed 2026-12-30: GCC's default contraction fused
  a separate multiply and add. With -ffp-contract=off, 0 of 300.)

Measurements added for the next decision:

- `bd_frame_profile = true`: a `[frame-phases]` line every 10 s with the Main
  Thread's update / wait / draw lists / submit, the Draw Thread's wait /
  render, and the objects posed per step against those no camera rendered in
  the last 3 frames.
- `bd_gpu_profile = 2`: `[gpu-hidden-by]` rows, the hidden-draw statistics by
  render target, pixel shader and render state (opaque / alpha-tested /
  blended, color and depth writes). Earlier runs: 60-75 % of the castle
  street's draws shade no pixel, with 65-77 % of the vertices (toon pixel
  shader: 59-66 % of ~1,500-1,900 draws). Whether those are occluded objects
  or passes that shade nothing by design decides what a visibility test could
  save on the Draw Thread, the GPU's vertex work and the animation.

Runs of 2026-11-15 evening (7c776ec), castle street: 20-24 fps against 19-23,
within the noise; yields 400-4,500 a second; no contended unlock left on the
Draw Thread (~85 % busy, ~90 % before). Curves average 4.7 keys: the bisection
rarely applies. `[frame-phases]`: the Main Thread's update is 32-35 ms for
~100 posed objects (5,300 bones), all of them rendered by some camera; update
+ draw lists + submit are the whole 45-50 ms frame. GPU 46.5 ms a frame by
shader: characters 13.9 ms (403 Kvtx, 68 Kpx: vertex work, 61-68 % of their
draws shade nothing), buildings and ground 11.6 ms (2,446 Kpx on a 514 Kpx
screen), the wind shader's foliage 6.9 ms (59 draws, 715 Kpx at twice the
buildings' cost a pixel), shadow map 6.2 ms (1,360-1,650 draws, no pixels).
The pixel shaders test alpha at their very end: a cut-out pixel pays for the
whole shader. Compiled with the color output dropped (only the alpha test
left), the three heavy pixel shaders are 4.1-4.4 KB of code against 13.3-14.3.

Measurement fixes (same day): bdRenderStep is the Draw Thread's whole loop and
never returns, so its half of `[frame-phases]` stayed at zero: the wait now
ends at sub_8246B5A8 (both threads call it right after their wait, now
"hooked") and the render at D3DDevice_ReleaseThreadOwnership. `[gpu-hidden-by]`
called nearly every draw "blended" (the game leaves the switch on with
ONE/ZERO) and hid the alpha test behind it: the rows now give the alpha test,
the blend factors when they are not ONE/ZERO, and the stencil test.

## Leaving out what nobody sees (2026-11-16, both off by default)

The castle street's runs with the fixed labels (a48b93b): every main-pass draw
blends (SRC_ALPHA / INV_SRC_ALPHA, the switch on for nearly all), so neither
a depth pre-pass nor a front-to-back order can be exact; the buildings
without alpha test shade 630-760 Kpx on a 514 Kpx screen (their order is
already good), the excess is 15-33 large alpha-tested draws (0.8-1.7 Mpx) and
the foliage (290-615 Kpx). [frame-phases]: Main Thread update 32-34 ms, lists
and submit 4-9; Draw Thread render 35-45 ms; 0-3 of ~100 posed objects not
rendered. What is left that keeps the picture: drawing less.

- `bd_occlusion_skip = true` (engine/visibility.cpp, gpu/occlusion_proxy.cpp).
  For each object of a view, when the view has drawn everything, a rectangle
  over its bounds at the depth of their nearest point is drawn against the
  depth buffer it was drawn into (nothing written: blend ZERO/ONE, early depth
  test forced) and its fragments are counted. After two answers in a row of
  "none passed", the newest at most 3 frames old, and the camera turned less
  than 3 degrees and moved less than the object's radius since, the object's
  nodes inside the tested bounds (grown by half) are not drawn. A blended draw
  that produces no fragment changes nothing, so a correct answer leaves the
  picture as it was; the risk is only an object uncovered faster than the
  margins (it would appear a frame or two late). Every object is tested every
  frame, and shadow passes are never touched. The first test of each frame is
  repeated without the depth test: if that counts no fragment the counter does
  not see the test and the feature turns itself off. Logs: `[occlusion]`
  (tests, hidden, not run) and `[occlusion-skip]` (objects and nodes left out).
- `bd_shadow_cull_unseen = 1` (engine/visibility.cpp). A sun shadow falls
  along the light, so a caster whose sphere (plus the shadow filter's reach)
  lies outside the outline of the camera's view volume on the plane across the
  light shadows nothing in view. The view volume is this frame's: predicted
  from the camera object the shadow pass gets, the matrix's place in it found
  by search, and the test only runs after 60 frames in which the prediction
  matched the matrix the main pass really used (it stops at the first
  difference). The sun's matrix must be affine (else nothing is culled). 1
  leaves frames with a plane reflection alone, 2 culls there too. Log:
  `[shadow-cull]`.

First runs with both on (2026-11-16, 5806a78, castle street): bd_occlusion_skip
sent ~120 tests a frame and ran none: they waited for the end of the view, and
by then the game had bound another target ("not run" 65-102 a frame). Now each
test is recorded right after its object's draws with the target and viewport
they went to, and the tests of a target run in the render thread just before
the game binds another render target or depth buffer (gpu/hooks/state.cpp),
when the pass has drawn everything into it; tests whose target is still bound
at the present are dropped. bd_shadow_cull_unseen found the view's matrix in
the view object at +0x8c and agreed for 743 frames in the first area, then in
the town differed every frame (1,569 differences), so it never culled: the
mismatch line now gives the size of the difference and whether the camera
object read again at the main pass matches (the game changing the camera
between the shadow pass and the main pass).

Second run (5e980d4): the tests ran (up to 121 a frame in the castle street),
7.6-15.2 of them found their object hidden, none left out. Two causes, both
fixed: (1) the test took the first g_mViewProj of each view and frame, and a
view sets several (in the town the first differs from the scene's by its whole
size: the sky's, without the camera's translation), so a rectangle could stand
in the wrong place; now each object is tested with the matrix in force at its
own draws (not tested at all if they used more than one). (2) An answer comes
back when the GPU has finished its frame, more than 3 frames after the test:
the age limit is 8 frames, the camera check stays as it was. For the shadow
cull, any matrix the camera's view sets in the frame may agree with the
prediction (a difference is decided when the view ends), but only one that
takes the camera's eye to x = y = w = 0: the scene's, not the sky's.
Measured on the way: only ~6-12 % of the tested objects were hidden, far
below the 61-68 % of characters' draws that shade no pixel: most of those
draws belong to objects that are visible (parts covered by the object itself,
for example), which this test cannot leave out.

Third run (631dc50, castle street): bd_occlusion_skip left objects out for the
first time: in the last 10 s window 8,137 objects (9,412 of 46,829 nodes, ~40
draws a frame of ~3,300), 39 of 81 tests a frame hidden; the Draw Thread's
render 32.9 ms against 36-39 ms in like windows without it; frame rate within
the noise (24.0 fps against 23.3). No visible difference reported in earlier
runs. bd_shadow_cull_unseen still never agreed: the place it had learned
(+0x8c) matched an identity matrix (scale 1.0, a menu's) and is not the
scene's. Now only matrices centered on the camera's eye are searched, and a
place that gives no 60 agreeing frames in 300 differences is searched again.

Fourth run (9215cd7, castle street): the shadow cull found the scene's matrix
(view times projection at +0xa0 and +0xe0, transposed) and agreed for up to
1,141 frames in a row; it left out 40-53 % of the sun shadow casters (15,454
of 37,315 in 10 s). GPU 34.4-42.0 ms against 44-48 in like windows before;
the Draw Thread's render 30.5-35.7 ms; the frame rate 22.6-23.4 fps, because
the Main Thread's update (33-34 ms) now sets the frame. In 237 frames (one
stretch in the town's first area) the main pass used a matrix up to 0.4 %
different from the predicted one, found only after the shadow map was drawn:
every caster now gets 5 % of the view outline's size more room.

## The keyframe sampler's calls by the calling convention (2026-11-16)

bdAnimKeyframeSample is 27-35 % of the Main Thread where the animation sets
the frame. Split by its calls (c3f6f74's profile, castle street): ~40 % in the
rotation part (three bdSinCos calls and the quaternion products), ~30 % in the
per-bone bookkeeping, the rest around the calls; around every call the copy
moved most of its registers through the context (483 moves at its 16 calls,
the vector ones as memcpy), because a callee might read any register.

`abi` after a name in localized.txt (tools/switch/localize.py): at its direct
calls the copy relies on the PowerPC calling convention. It writes back only
argument registers it changed since the last call (r1, r3-r10, f1-f13), and
reloads only the return registers and the argument registers a later
write-back may move; scratch registers (r0, r11, r12, f0, v0-v13) stay in
their locals. For functions whose callees take no vector arguments (the
sampler's: bdSinCos, the translation and rotation key samplers, the curve
functions, itself). 483 -> 279 moves, no vector ones. A liveness pass that
counts only the code's own reads found nothing read after a call but r1 and
the results (and v0, through `l_v0 = vTemp;`, a full write the pass does not
recognise). localize_check.py compares an abi copy's argument registers at
its calls and r1, r3, f1 and the preserved registers at the end: 300 runs on
AArch64 (qemu), 154 identical, 145 cut off by the timer, 1 emulator crash
(seed 201) that the copy without abi has as well.

## Draw Thread: what of its work could move (2026-11-17)

Castle street, 46feff5 base route: the Draw Thread is ~59 % busy. Our own
code is ~15 % of its samples: the draw snapshot (IssueDraw, the delta
constant capture, ~5 %: it has to run when the game draws, the game changes
that state right after), and the lookups of the host buffer and texture
behind SetStreamSource / SetIndices / SetTexture (~5 %, data-cache misses and
a mutex). The lookups cannot move to the render-queue thread: a texture can
be evicted between the draw and its turn there, and a later lookup would miss
it (the green debug texture). ResolveGuestTexture took g_mirror_mutex for a
map probe on every call; it now answers through a LookupCache kept equal to
g_native_mirrors under that mutex (the physical buffers already did this).

### Dynamic resolution: frames drawn at the old size (2026-11-17)

After each change the picture sat in the top-left corner for a few frames.
Every host target, copy and resolve was already at the new size ([dr-diag]),
so the old size came from the game: the renderer's own screen size
(0x1A38/0x1A3C, now written by the rebuild) and the draw lists built before
the change, whose viewports keep the old size. The SetViewport hook reports
each viewport with its target (Output::NoteViewport); for 12 presents after a
change, a frame with a viewport of the old size inside a target of the new
size is not shown, nor the present after it (the presented image is the
previous frame's composite), and the last image stays on screen.

Correction (same day, video at 30 fps): the corner frame was one frame per
change, and no game viewport differed from its target. The new targets are
seeded from the fullscreen chain head with a 1:1 copy, and right after a
change that head is of another size (the old render size, or a 1280x720 game
texture), so the old-size picture landed in the top-left corner under the
blended composite. During the presents after a change, a seed of another
size is skipped and the frame is not shown. Writing the renderer's screen
size at each change was reverted: the game's 2D layout (the dialog box text
clip) expects the size from the renderer's creation.

Stutter at each change (same day): every change hid about four frames (two
for the old-size seed and the present after it, two more from the older
fixed hold), a quarter of a second at 20 fps, and a seed from any other size
counted, so a 1280x720 game texture as chain head (a normal, stretched seed)
hid up to 10 frames. Now only a seed of the previous render size makes a
frame stale, and the fixed two-frame hold is removed.

HUD and picture size at each change (same day): 960x540 is rounded to
960x536 (aspect 1.791) while 768x432 is exactly 16:9, and the render size's
own aspect drove the projection, the 2D layout fit (design overscan, active
above 1% off 16:9) and the present fit (1280x712 against 1280x720). So the
HUD moved sideways and the picture changed height at each change. With
dynamic resolution on, RenderAspect now gives the aspect of the configured
size as rendered (960x536) at every size, so each size looks like the
configured one.

Controller ported from the Lost Odyssey port (same day, the user's request):
`src/platform/switch/dynamic_resolution.h` is its `Controller` as it was. The
GPU time is measured over half-second windows: two in a row over 92% of
`bd_switch_dynamic_gpu_ms` step down (two rungs over 125%), at least 1 s after
the last change; six in a row with the next height predicted under 80% step
up, at least 3 s after it. Heights are multiples of 9 under the configured one,
in rungs of 36, down to `bd_switch_dynamic_low_height`. Kept from before: with
FSR (`bd_switch_fsr` >= 1) a change goes straight to either end, and the test
mode (`bd_switch_dynamic_test_s`). This replaces the moving average and the
95% / 2 s rule above.

Black flash at each change (same day, after the Lost Odyssey controller): the
seed of the old size was skipped, so the composite target started undefined
(black) and the next frames seeded from it. The seed is made again (the copy
stretches it to the new size) and the frame is still not shown.

renut-nx (ChanseyIsTheBest/renut-nx, GPL: ideas only) does it host-side:
the game always draws at its own 720 and the host scales the targets by a
"scale code" whose heights the shaders read from a constant. A change is the
same render-target switch its menus make: the game is never told, nothing is
rebuilt by the game, each code's targets are retired and built again lazily
at their next use. That is the Lost Odyssey model too.

Verdict (same day, castle street in test mode): the GPU time measured at
768x432 was 48.4 ms a frame, at 960x540 46.6-50.4 ms: 36 % fewer pixels save
at most ~2 ms, the frame rate is 20 fps at both. The street's GPU time is
vertex and geometry work, not pixels (as renut-nx found for its city). A
change also still showed two black frames at a change up and about ten
frames of garbage during a loading screen (new targets shown before they were
drawn). Left in as experimental, off by default (README).

## Geometry cost: skinned meshes drawn more than once (2026-11-17)

`bd_skin_census = true` (Draw Thread, a few microseconds a skinned draw): every
10 s a `[skin-census]` line with the skinned draws a frame (vertex shaders
that read past float register 60, exMatrix) and how many of their vertices
belong to a draw of the same mesh (streams, indices, range) with the same
bones (a hash of the vertex constants from register 60 on) already drawn in
the same frame, in all and by vertex shader. That is the most a "skin once a
frame, reuse in the other passes" change could save of the skinning, before
deciding to build one.

Census result (castle street, 15:25-15:26): 1,500-2,300 draws and 580-850
Kvtx a frame read past register 60, nearly all the street's vertices, so
"skinned" by that test is too wide; 14-17 % repeated. The vertex shader rows
say more: `bd_toon_vs_env` (characters in colour) 351 Kvtx, 1,269 draws, 12.2
ms with its pixels, and `bd_shadownull_vs_env` 351 Kvtx, 1,196 draws, 3.6 ms:
the same characters once more, depth or shadow only. Skinning them once would
remove at most part of those 3.6 ms (the shadownull pass would still
transform), less the compute pass that skins: ~2-3 ms of ~48, for the largest
change to the shader pipeline yet. Not done.

Every row costs about 3 us a draw for ~290 vertices (shadownull, normal,
small shaders alike), and the street has ~4,300 draws: up to ~13 ms if that
were per-draw cost rather than vertex work. `bd_debug_draw_cap = 3`
(measurement, breaks the picture) keeps every draw's state, constants and
binds but draws one triangle: the GPU time left is the per-draw cost.

Per-draw cost again (same day, `bd_debug_draw_cap = 3`, castle street, the
census on in both runs, so their frame rates do not count): GPU 37-41 ms a
frame against 13-14 with one triangle a draw; the shadow map 5.7 against 0.5
ms over ~1,300 draws, so a draw as such costs ~0.4 us (~2 ms for 4,300). The
rest of the 13 ms is screen passes and the present.

## Where the vertex time goes (2026-11-17)

The 2026-11-12 split of the main pass (pixels 14-15 ms, vertex reads and
triangles 8-10, per draw 3-4, the rest ~15-20 "vertex shading") left that
last part a remainder, and reading the bones at element 0 (bd_toon_vs_env
725 -> 598 instructions) changed nothing, so it is not the shaders'
arithmetic. `bd_deko3d_diag_cycle = true` runs, every other 10 s window, the
next of: 2 no pixel work; 128 rasterizer discard (the vertex work runs, no
triangle is set up or filled); 128+64 that, with every vertex shader replaced
by one that only reads the position (the game's main renamed and never
called); 128+64+16 that, with the vertex buffers at stride 0; 8 one triangle
a draw. Differences: pixels = off - 2; triangle setup and fill = 2 - 128;
vertex shaders' own work = 128 - (128+64); vertex data reads = (128+64) -
(128+64+16); per draw = 8. `[gpu-prims]` (every window, deko3d) adds the
hardware counters per frame: vertices in, vertex shader runs, triangles in,
into and out of clipping, pixel shader runs.

Result (2026-11-17 19:54-19:58, castle street standing still, two rounds,
the windows agree to 0.1 ms): normal 44.4-44.8 ms a frame; no pixel work
22.4; rasterizer discard 16.6; + minimal vertex shaders 6.3; + stride 0 5.6;
one triangle a draw 8.7 (its first triangles are large: 7.7 M pixel shader
runs). So:

| part | ms a frame |
|---|---|
| pixel work (fine raster, pixel shaders, blending) | ~22.2 |
| vertex shaders' own work | ~10.3 |
| triangle setup, clipping, culling, coarse raster | ~5.8 |
| draws as such, screen passes, present | ~5.6 |
| vertex data reads | ~0.7 |

[gpu-prims] per frame: 1.38 M vertices in, 1.10 M vertex shader runs (0.80
a vertex in), 1.13 M triangles in, 1.06 M out of clipping (93-94 %), 10.2 M
pixel shader runs (~9.7 a visible triangle). The vertex data reads, blamed
for 8-10 ms on 2026-11-12, are under 1 ms: that run's stride 0 also removed
the triangles. Pixel work is half the GPU time; by shader (15:26, bd_gpu_profile
2) the buildings' pixel shader 2.3 Mpx / 11.1 ms, the foliage 0.6 Mpx / 6.6
ms (twice the buildings' cost a pixel), the characters 62 Kpx / 12.3 ms
(vertex and triangle work).

Pixels kept by pixel shader (same day): bd_gpu_profile = 2's `[gpu-shaders]`
rows now end with the share of each pixel shader's runs whose pixels were
kept (the hardware's samples passed against its pixel shader runs). The rest
were computed and then cut out by the alpha test or rejected by a late depth
test: the pixel work an earlier alpha test could save. Before building one:
uam (Mesa's GLSL front end and nv50 codegen) has no demote-to-helper, only
discard, so a pixel dropped early could change the texture detail its quad
neighbours compute from their derivatives at a cut-out's edge; the gradients
would have to be taken before the test.

Result (23:52-23:54, castle street, three windows): pixels kept, buildings'
shader 99 %, characters' 100 %, the wind shader's foliage 36 % (482 Kpx, 6.0-6.3
ms a frame). Only the foliage can gain from testing alpha first.

`bd_deko3d_early_alpha` (2026-11-18, off by default):
`tools/switch/deko3d/glsl_early_alpha.py` gives the pixel shaders in
make_dk_shaders.py's EARLY_ALPHA_SHADERS (the foliage's, BEE9FB4516ADF0EF) a
copy of their body that only returns whether the alpha test fails, behind
REBLUE_EARLY_ALPHA, which plume defines with the setting (and the build's DKSH
cache has those variants too). A 2x2 quad whose four pixels fail is discarded
before the shader's work (fine derivatives of a 0/1 flag tell the quad's other
three); any other quad runs the shader as before, so no kept pixel loses the
neighbours of its texture derivatives (uam has no demote-to-helper). Without
the define uam's code is byte for byte the same (14,848 bytes); with it 20,224:
the alpha slice (the colour textures) is not shared with the rest, so kept
pixels compute it twice. Gain = cut pixels in whole quads x the 64 % of the
shader they skip, less the slice the others repeat: 1-2 ms of the foliage's 6
expected if most cut pixels are in whole quads.

A/B (2026-11-18 19:45-19:54, castle street, bd_gpu_profile 2, five steady
windows each): off, the foliage's pixel shader 6.98-7.18 ms a frame, 11.9-12.2
us/Kpx, GPU 47.0-47.2 ms; on, 8.51-8.70 ms, 16.5-16.8 us/Kpx, GPU 49.6-50.0
ms. The early test costs more than it saves: every pixel pays the alpha slice
once more (uam does not share it with the rest), and too few cut pixels are
in quads cut out whole to make up for it. Left in, off by default; not worth
more work.

## Far characters posed every other frame (2026-11-24, off by default)

The 1.3.6-to-now comparison (standard route, fresh PGO profile) left the frame
rate where it was: in the castle street the Main Thread's update is 30-34 ms
(about 70 % animation, ~100 posed characters), the Draw Thread 34-45 ms in
the busiest windows, the GPU ~35 ms. `bd_anim_far_half_rate` (a share of the
screen's height, 0 off) is the first option aimed at the animation that
changes the picture: a character whose bounds looked smaller than that in
every view that drew it in the last 4 frames (engine/visibility.cpp,
MeasureSize, from the same node spheres as the occlusion test) is posed every
other step. bdAnimationUpdate still runs every step, so the clip cursor,
events, effects and collisions are as before; only sub_82289888, a slot's
keyframe sample (memset of the slot's 48 bytes a bone, then every bone at the
slot's time), is replaced on the other step by the bytes that slot's buffer
got on the step before, when the skeleton and clip are the same
(frame_interp.cpp). The animation keeps its speed; the far character's pose
changes 15 times a second instead of 30. Characters alternate by address, so
half of them sample on each step. The log gets an `[anim-lod]` line every
10 s: animation updates, those of small characters, pose samples and how many
were replaced. Not measured yet.

First run (13:40-13:41, castle street, 0.15): 6,300-9,300 of 18,000-25,700
animation updates a 10 s window were of small characters, but only 12-71 of
their 7,000-10,500 pose samples were replaced: the saved poses were kept by
pose buffer, and the game alternates a slot's pose between two buffers from
step to step, so the saved one was always two steps old. They are now kept
by object and clip.

Second run (15:32-15:33, castle street, 0.15, 5cc9fe5): half of the small
characters' samples replaced as meant (3,300-5,400 a 10 s window, 22-27 a
step). The Main Thread's update in the street's windows: 25.8, 29.7, 31.3,
29.6 ms against 32.1, 31.3, 32.2, 32.4 in the first run (nothing replaced):
1-3 ms, 5-10 %. The frame rate does not move: in those windows the Draw
Thread renders 36-44 ms and the Main Thread waits for it 7-19 ms a step.

## Shadow culling was off since 2026-11-17 (found 2026-12-30)

`[shadow-cull]` in every log from 46feff5 (2026-11-17) on: `0 of ~30,000 sun
shadow casters left out`, with the test on and the matrices agreeing; 9215cd7,
one commit before, left out 40-53 %. c3f6f74 had given every caster 5 % of the
outline's size as room for the camera moving between the two passes. The
outline reaches to the far plane, so 5 % of it was more than the town. No run
since measured with shadow culling, the 1.3.6-to-now comparison included.

Now the room follows the camera: twice the eye's movement since the last shadow
map, a view volume 10 % wider and taller for the turn, and no culling in a frame
after a cut or a turn of more than 1.5 degrees. Host test (400 random cameras
moving in a town, 60,000 casters, the main pass's camera up to one frame of
movement off): 73 % left out against 5.7 % before, none whose shadow volume
enters the real view. Not measured on the console yet. Check the
`[shadow-cull]` line's count, not only its "on".

## Cheats menu and fast-forward (2026-12-30)

L3 + R3, after the Lost Odyssey port's menu. `engine/cheat_menu.cpp` runs in the
pad poll on the Main Thread, so every edit is made there with the scene update
stopped (`CutscenePause::HoldForMenu`); `ui/cheat_overlay.cpp` draws a copy.

- Item ids are the row numbers of `ItTb.u16` (437). Groups follow the camp item
  screen's own sorting (`sub_822E2430`: record +0x18 category, +0x1C kind). Key
  items and magic books (category 3, kind 2, which teach on pickup) are left out.
- EXP: `sub_823B3DD8(player, level)` is the total a level takes. Ranks:
  `sub_823B4600(class, rank)` the SP, `sub_823B46E0(player, class, rank)` the
  rebuild, as a heart item does it (`sub_82368680`), then `Player_RecalcParams`.
- Accessories: `sub_82368D00(slot, id, player, 0)`, the equip screen's. The
  story collars (201 to 204, fifth slot) are neither offered nor replaced.
- Fast-forward repeats bdMainGameStep's update section (0x82126B78 to
  0x82126C10) right after the wait for the Draw Thread, where nothing is being
  drawn, with interpolation off and the 30 fps cap. Extra updates stop after
  80 ms a frame. Each one costs a full update, so where that is ~30 ms (castle
  street) there is almost nothing to gain.
- Its button is L3 (`bd_fast_forward_button`: R3 or Minus instead), on and off. The game
  reads raw buttons 6 and 7 (L3, R3) only behind its debug flags and in its
  tools, and 5 (Back) otherwise only in the camp menu (`sub_822D8238`).

The loading test looks at the icon's fade (Loader +0x84): its task (+0x88) lives on
once made, so testing the task alone kept the menu shut for good (fixed
2026-12-30). A refused L3 + R3 now writes its reason to the log (`[cheats]`).

## One float mode, LTO on the libraries, exact float contraction (2026-12-30)

Three ideas from ChanseyIsTheBest/renut_nx_ultimate_base's guides (GPL-3.0:
ideas only, own implementation). Not measured on the console yet.

- **`-ffp-contract=off` and `-fno-strict-aliasing`** on the game code, re:Blue's
  and the LTO link. GCC fuses separate multiplies and adds by default. The
  Xenon's own fused vector operations (`vmaddfp`, `vnmsubfp`) are now said in the
  generator (`rex::ppc::simde_mm_vmaddfp`, `_vnmsubfp`); the scalar ones were
  `std::fma` already.
- **LTO and PGO on plume and the SDK** (see Profile-guided optimisation).
- **One float mode** (`-OneFloatMode`, `REX_FPCR_ONE_MODE`, off). The recompiled
  code switches FPCR between vector math (denormals flushed) and scalar math (not
  flushed); each write drains the A57's pipeline. With this all game code runs
  flushed: 4,860 FPCR writes in the localized copies become 0. The copies are
  11 % fewer instructions by that alone, 11 % more with the exact moves below
  (mostly their slow paths, which PGO puts aside). Not exact: a scalar single under 2^-126 becomes zero.
  Harmless for a value fading out, wrong for a small integer the game copies
  through a float register, so it is counted first:
  1. `run-switch-build.bat -DenormalCensus` (build folder `out\switch-census`,
     slower than a normal build). Play a town, a battle, the menus, a cutscene.
     It writes `sdmc:/switch/reblue/denormals.txt` every 15 s.
  2. `run-switch-build.bat -DenormalReport <denormals.txt>` names the places (in
     `switch-build.log`). It needs `out\switch-host\denormal_sites.txt` of that
     same build.

  First count (2026-12-30, 6 minutes: cheats menu, castle street, events, a
  battle): 474 places in 23 functions of 138,018 places. By number nearly all is
  the reverb's tail (`sub_8267E...`) and movement fading to nothing. But eleven
  functions copy integers, packed coordinates or text with lfs / stfs (item
  records, `bdMindowsCreateNode`'s 120x6, the characters of a name): flushed,
  those would be zeros. So `tools/switch/single_moves.py` (host stage, every
  build) follows each float register through each function and marks the loads
  and stores whose value may be a copy (26,553 of 51,402 and 30,138 of 41,355);
  `rex::ppc::LoadSingle` / `StoreSingle` keep a denormal there. Every denormal
  single was tested both ways. A plain copy costs one compare more and no
  conversion. What is still flushed is arithmetic's.

Each of these changes the code the profile was taken from: take a new PGO profile
with the options the final build uses.

`localize_check.py` (AArch64 under qemu, 40 runs a copy, 854 copies, against the
code before): 11 copies differed from their originals before the change, 13 after.
New: `sub_824908B0` by denormals in the test's random registers (GCC may move a
scalar operation over an FPCR write), `sub_82492948` by a NaN's payload bits.
With `--define REX_FPCR_ONE_MODE=1`, after `single_moves.py`: 11 of the 42 that
had differed in any form still do, nine of them as before the change, the others
by a NaN's payload and in one run of a test that mostly crashes.

## Graphics presets (2026-12-30)

Choosing Ultra stopped the game: the PC's bundle asks for a 2560x1440 scene with
8x MSAA and an 8192 shadow map, and the next `dkQueueAcquireImage` aborted on a
queue already in error. The Switch has its own bundles now (`gpu/settings.h`, no
supersampling, at most 4x MSAA and a 4096 shadow map), and values past those
limits from an old config are held to them, so a saved Ultra still starts. The
new Ultra was drawn on the console the same day (title and settings screens).

## Shader instruction order and barriers (2026-12-31)

`bd_deko3d_shader_order` (on; read at start): uam patch 9
(`thirdparty/uam/PATCHES.md`, `nv50_ir_order.cpp`, our own code; the idea of
ordering after register allocation from renut_nx_ultimate_base's uam patches 18
and 45, which report 27.6 -> 26.3 ms in PGR3 and, with a third pass, 1.2 ms in
Unleashed). The same instructions and registers in another order, so the same
picture. The build compiles every shader both ways (`host-stage.sh`,
`uam_flags`), so either setting starts from the build's cache; the vertex
variants with folded masks are compiled on the console in the first run of each
setting, so compare second runs.

Checked on the build machine over the 290 variants (18,699 blocks, 3,906
changed): 0 errors in values or timing, four planted mistakes caught; with the
setting off the code is byte for byte the old one. Estimated clocks of one warp
(all blocks once, waits included): all variants -9.5 %, buildings
(FB83DD3F5E67CEB7) -6.5 %, characters' vertex shader (941E04676ACE94C0) -17 %.
Other warps run in those waits, so the frame gains less than that.

First A/B (2026-12-31, 720p, castle street, same build, early alpha off in both;
GPU ms): on 57.7 / 62.6 / 58.8 / 39.9 / 31.9, off 60.7 / 65.4 / 53.0 / 35.2 / 31.3,
with other K vertices and K pixels in each window. A fit of the "off" windows by
vertices and pixels puts "on" about 2 ms lower on average, but the fit itself
misses by up to 3 ms: not proven. A run standing still would settle it.

What bounds it: the buildings' pixel shader is ~100 blocks, mostly tests of the
draw's bool constants (19 bits of `g_Booleans`), and uam waits for all barriers
at each block's start. Folding those bits per pipeline, as
`bd_deko3d_fold_vs_masks` does for vertex shaders, was not tried then (see
"Copies, switches and tiles" below): with the
castle street's own values (`[gpu-bools]`) the shader goes 1,224 -> 828
instructions but the ones that go are skipped by jumps today, and registers only
63 -> 59 (the shadow filter needs them).

## Loaded resources found through an index (2026-12-31)

`bd_resource_index` (on; read at start; `src/engine/resource_index.cpp`). Each
kind of resource (textures, models, motions, sounds...) has a manager with a
linked list of what is loaded. `bdSoundFindCueByName`, every kind's search by
name, reads two cache lines an item from the first on, and a new item's
constructor walks the list for its end (`sub_8217AE90`, textures): 5-12 % of the
Main Thread in the castle street, an estimated 1.5-3 ms. Items are added at the
end by thirteen constructors, which name them at once, and taken out only by
`sub_8217D338`, once a frame and only when the manager is flagged. So an index
(items in order, CRC to item) follows the additions from its last item and is
made anew after a removal pass. Threads other than the one that runs that pass
use the game's code.

Checked on the build machine against the game's code on a second copy of memory:
419,464 searches (357,603 found something), 10,892 additions, 9,392 removals, the
same results and the same memory. On the console the first 20,000 calls and one
in 256 after that also run the game's search; a difference is logged and turns
the index off. `bd_frame_profile` adds `[resource-index]` every 10 s: searches,
additions, items not walked, indexes made. Both functions left `localized.txt`.

First run (2026-12-31 10:26, 720p): 20,000 calls identical, and the estimate above
was wrong. The street itself has no searches and no additions: all 14,000 searches
and 6,700 additions were while loading (7-13 million list items a 10 s window not
walked, lists of up to 6,549 items). The profile windows the estimate came from
included the loads. No gain in the street's frame rate; the castle's load took
4.0 s, as before (its calls were still being checked, so both searches ran).

## Upstream since 1.3.1, checked for speed and for the Undersea Caverns crash (2026-12-31)

re:Blue 1.6.0 (225 commits past our base), ReXGlue 0.16.1 (811 past ours).
Nothing taken:
- `d4ce8b0` (bones, shadows, interpolation): its bone work only runs with frame
  interpolation, which is off in the slow scenes (30 fps cap); its partial
  constant swap is what `bd_deko3d_delta_constants` already does.
- `9993c3d` (per-draw textures and samplers): remembers each texture slot between
  draws. Here that work is on the render queue thread, not one of the limits;
  worth another look only if it becomes one.
- ReXGlue's jump table fixes (`aeaeadd`, `7d8175e`, `5f7e1d4`): all 358 tables in
  `generated/` were compared with the limit the game tests before them: 350 have
  exactly that many cases, the other 8 (no plain compare in reach) were read by
  hand or have more cases than they can use, none fewer. Its fixes for `rotld`,
  `crnot`, `crset`, `crclr`, `crmove` and `mftbu`: the game's code has none of them.
  So the crash is not one of those.

## Three steps towards 30 fps at 720p (2026-12-31)

Each has its own setting, on by default and read at start; none changes the picture.

### Animation poses natively, on two cores

`bd_native_anim_sample`, `bd_anim_two_cores` (`src/engine/anim_pose.h`,
`anim_sample.cpp`). Sampling the animation clips (`sub_82289888` and what it calls)
is the largest part of the Main Thread in the street. A clip is flattened once into
a compact copy (`Plan`: which bones it moves, its curves and keys in the order they
are read), and the pose is computed from that with the same operations and roundings.
The copy needs no guest memory and has no shared state, so a helper thread can do it:
at a step's first `bdAnimationUpdate` the poses the last step wanted are given to it,
at the times the game will ask for (cursor + rate * speed, wrapped or held at the
end, read from the slots). At `sub_82289888` the Main Thread takes a finished pose
only if clip and time agree bit for bit, else it samples natively. The game's code
still does the clips of another type and the ones that move only part of a body (a
bone name in `0x82DC99E8`). Plans go when the game takes resources out of its lists,
and are made anew when the clip's header or tracks are not what they were.

Checked on the build machine (qemu, both float modes) against the recompiled code:
2.4 million bones, 0 different, six planted mistakes caught; the two threads with
clips and speeds changing underneath: 207,000 poses, 0 wrong, 93 % from the second
thread. On the console the first 3,000 poses and one in 256 after that are compared
with the game's; a difference is logged and turns it off. `[anim-sample]` (with
`bd_frame_profile`) every 10 s: poses a step, how many came from the second core, the
Main Thread's own time, wrong guesses, part-body poses left to the game.

`sincos_native.h` is bdSinCos's arithmetic, moved out of `fast_math.cpp`.

### The lit pixel shaders

`bd_deko3d_shadow_gather` (`tools/switch/deko3d/glsl_shadow_gather.py`): the sun
shadow reads six 2x2 footprints a pixel with one gather each, and had a branch for
each with four clamped fetches for footprints over the map's edge, because the shadow
map's sampler may not clamp. A gather through sampler 0 (linear, clamp to edge) gives
those same texels, so the bounds tests, the clamps and the branch go. All 76
footprints in 14 shaders. Instructions, with the street's own switch values:
buildings (`FB83DD3F5E67CEB7`) 876 -> 570, characters (`DEE2B1556C478B0C`) 1,056 ->
750 (156 of the ones gone were only run at the edge).

`bd_deko3d_fewer_registers` (uam patch 10, needs `bd_deko3d_shader_order`): with the
branches gone the most registers are needed inside one long block (all footprints
fetched, then all added up), where order matters. As shipped, both together:
buildings 63 -> 50 registers, characters 63 -> 48; with the switch values folded they
would be 47 and 44. The GPU keeps 8 warps a quarter of its SM at 64 registers, 9 at 56
and 10 at 48.

Drawing the last pass straight to the screen, as renut_nx_ultimate_base does, was
looked at and is not possible here without changing the picture: the present applies
the game's gamma and the TV colour curve, after everything (HUD included) has been
blended. Its shader is cheaper instead (`gamma_correction_ps.hlsl`, deko3d only): the
curve's six `pow()` a pixel are polynomials, at most 0.0009 of an 8-bit level away; at
the game's exponent (0.5) all 256 levels give the same output. It took 0.9 ms.

### Prefetching on the Draw Thread

`bd_draw_prefetch` (`src/engine/draw_prefetch.{h,cpp}`). In the profile the waits of
`bdSceneNodeDrawSingle` and `SetStreamSource` are a few loads. The bones' matrices are
asked for as soon as the command list has named the bones (a line `localize.py` puts
in the copy, `INSERTS`); the next draw's shape, command list and buffer records are
guessed from the last frame's order (`[draw-prefetch]` says how often it held). These
loads are ~6 % of the thread's busy time, so 1-2 ms at most, and only where the Draw
Thread is the limit.

### First console run (2026-12-31 12:51, 720p, all on)

| Castle street | before (10:26 run): fps, GPU, Main update | now |
|---|---|---|
| Busiest | 15.9-17.3 fps, 57.7-62.6 ms, 25-26 ms | 17.6-18.6 fps, 53.2-56.8 ms, 22-23 ms |
| Less busy | 16.9 fps, 58.8 ms, 27.4 ms | 20.5 fps, 48.9 ms, 23.2 ms |
| Lighter | 24.7 fps, 39.9 ms, 27.5 ms | 28.7 fps, 32.6 ms, 22.8 ms |
| Quiet | 28.9 fps, 31.9 ms, 27.2 ms | 30.0 fps, 27.3 ms, 21.5 ms |

The windows held a little less to draw this time. Against a fit of the morning's
windows by vertices and pixels (it misses by 2-3 ms), the GPU is 2-8 ms faster.
3,000 poses identical, then 59 of 68 a step from the second core (4.7 ms there), 0.6-0.9 ms
left on the Main Thread, no late ones. The present went 0.9 -> 0.8 ms.

`[draw-prefetch]` found 0.0 %: the Main Thread also calls
`D3DDevice_ReleaseThreadOwnership`, which ends the frame, and dropped the recorded
order each time. Fixed: only the thread that drew ends it. The bones' prefetch did
run: `bdSceneNodeDrawSingle` is 16 % of the Draw Thread's busy time in the busiest
windows (34 % in the morning's profile; three windows of samples each).

## Copies, switches and tiles (2026-12-31, second round)

### Whole-target copies nobody needs

`bd_skip_target_copies` (on; read at start). Every screen made 4.0 image copies a
frame, the castle street 4.5. Two causes:
- The game takes a surface again while a texture still shows what was resolved from
  it: the picture was copied into the texture. Now the two swap images
  (`HandOverSurfaceLocked`, `resolve.cpp`): each image goes with its view, its
  descriptor slot and its layout. The surface can still get at its earlier picture
  (EDRAM kept it, and on deko3d `discardTexture` does nothing, so it was there
  before): a link the other way, copied at the next bind only if that does not
  write over everything.
- A fresh full-screen target starts with the picture before it. Not when the first
  draw writes every pixel (`OverwritesTarget`, `hooks/draw.cpp`): one of the 18
  `bd_pe_ps_*` shaders with `bd_pe_vs`, no blending, test, mask or cull in the way,
  and triangles proven to cover the target (`quad_cover.h`). Full clears likewise.

Checked on the build machine: `CoversTarget` against a rasterizer, 400,000 draws,
98,970 claims, 0 wrong. The target code itself with a pretend GPU that tracks what
is in each image: 800 random sequences of 4,000 steps (surfaces taken again, target
changes, draws, clears, resolves, textures destroyed), what every draw and texture
read sees is the same with it on and off. The same test found three mistakes in
earlier versions. `[target-copies]` every 10 s: copies made and left out a frame,
and why the ones made for a draw were (kind, last pixel shader).

### The shaders' switches decided in advance

`bd_deko3d_fold_ps_switches`, `bd_deko3d_fold_vs_switches` (on; read at start). The
game's shaders test up to 20 bits of the draw's bool constants. The draw's first
bool word, cut down to the bits the shader tests (`Deko3DSwitchMask`), is now part of
the pipeline (specialization constants 930 vertex, 931 pixel), and plume writes it
into the GLSL in place of the read. Instructions with the shadow gather, buildings
918 -> 570 (50 -> 47 registers), characters 1,002 -> 750 (48 -> 44), the characters'
vertex shader 522 -> 156-240 (40 -> 33-37). Most of what goes was jumped over before,
so the gain is the tests, the registers and longer blocks, not the count. Rounding in
the last bit can differ where uam now joins a multiply and an add across a removed
test.

A folded pipeline is made on a background thread and the ordinary one draws until it
is there, so the first minutes in a new place run partly without. The
compiled shaders stay in the cache, so compare second runs. At most 2,048.
898 variants (every shader, six words each) compile, and uam's order checker finds 0
errors in their 267,000 blocks. `[fold-switches]` every 10 s: lookups with and
without, made, failed, queued.

### Tiled caching, a trial

`bd_deko3d_tiled_cache` (0 = off; 64, 128 or 256 pixels a side; read at start).
Maxwell's tiled caching for passes with colour and depth of at least 640x360, flushed
before every barrier and target change. Colour and depth of the scene are 12 bytes a
pixel: 192 KB for a 128 tile, 48 KB for 64, against 256 KB of L2. Elsewhere it gave
-4 ms (tw2de), +4 ms (vivapinata), +12.5 % a draw (N&B), nothing (SSASR). Pass times
mean little with it on; compare the frame rate.

### First console run (2026-12-31 14:17, 720p, all on, tiled caching 128)

Castle street after the second warp (14:23:40 on), against the 12:51 run:

| | 12:51: fps, GPU, scene pass | 14:23: fps, GPU, scene pass |
|---|---|---|
| Busiest | 18.6 / 17.6 fps, 53.2 / 56.8 ms, 38.7 / 40.2 | 20.1 / 19.2 fps, 48.9 / 51.7 ms, 36.1 / 36.7 |
| Less busy | 20.5 fps, 48.9 ms, 33.6 | 22.8 fps, 44.0 ms, 29.9 |
| Lighter | 28.7 fps, 32.6 ms, 19.2 | 29.6 fps, 29.1 ms, 16.9 |
| Quiet | 30.0 fps, 27.3 ms | 30.0 fps, 25.1 ms |

2-5 ms of GPU at nearly the same vertices and pixels. How much of it is the tiles is
not known: everything was on. Image copies 4.5 -> 2.5 a frame, all from the images
handed over; no starting picture was left out. One of the three a frame is made for a
draw without vertices of its own, two for `bd_simple2d_ps`; the log now says which
draws. `[draw-prefetch]` finds 93-95 % in the street. All folded pipelines there were
ready (0.0 without).

The first load of the street stood still for 66 s (12.6 s before it). The lit shaders
take 8-12 s each on the console (up to eight orders are tried, uam patch 10), and the
compiler ran at 0x2C on core 3, above the XAudio engine threads (0x2D) there: most
likely the load waited for sound. Now the folds' compiles are marked
(`Deko3DCompileInBackground`): priority 0x3B while only those are queued, any other
compile goes first, and one that is under way gives up between two orders
(`uam::interrupt`) and starts again later. The build also compiles the combinations of
`tools/switch/deko3d/known_switches.txt` (its texts give the console's cache keys:
checked with the one this run dumped). The console writes the ones it made to
`logs/shader_switches.txt`, to add there.

### Tiled caching measured (2026-12-31 14:57 and 15:03, 720p, same build and route)

| Castle street | 128 px: K vertices, GPU, scene pass | off: K vertices, GPU, scene pass |
|---|---|---|
| Busiest | 1510, 50.3 ms, 36.4 | 1509, 46.1 ms, 32.2 |
| Lighter | 727, 34.2 ms, 20.8 | 753, 33.3 ms, 19.9 |
| Quiet | 438, 25.6 ms, 14.3 | 428, 23.6 ms, 11.9 |

It costs 1-4 ms, all in the scene pass: it stays off, not worth trying again. So the
gain over the 12:51 build is 7-11 ms of GPU in the busiest spot without it (53-57 ms
then), not the 2-5 of the run above. The frame rate there did not move (19.7, 19.9):
the Draw Thread is the limit too now (46.0 ms). The longest frame was 0.6-0.7 s; no
shader was compiled on the console in the 128 run, so the freeze's fix is not proven.

What the scene's draws would need to be proven opaque (for a depth pass first, see
2026-11-16): in the buildings', characters' and foliage's shaders the output alpha is
the base texture's alpha (1 with g_bIgnoreAlpha) x g_vObjectDiffuse.w x the vertex
colour's alpha.

## The Draw Thread's own costs per draw (2026-12-31)

With the tiles off the Draw Thread (46.0 ms) is as long as the GPU (46.1 ms) in the
castle street's busiest windows, at ~4,700 draws a frame. About a third of its samples
are our hooks, not the game. Changed, none visible in the picture, no settings:

- **Checked reads per object.** The tests in front of `bdSceneNodeDrawSingle` (small
  shadow casters, small objects in a reflection, hidden objects) used `try_at()` 7-13
  times an object, each taking the heap's lock and looking the page up. `live_at()`
  (`core/live_ptr.h`) validates each page once a frame, without a lock.
- **Vertex buffers.** `SetStreamSource` read a per-thread entry, often a slot of the
  shared table, then two lines of the buffer's record. `FindVertexBinding`
  (`gpu/physical_buffers.cpp`) keeps host buffer, offset and size in one line, dropped
  by the map's generation. The per-thread tables have 1,024 places (256 before) and
  are allocated by the threads that use them.
- **Draw records** are made where they are sent from, not cleared, filled and copied.
- **Thread-local lookups** in the render queue: one a record, three before.

Host tests: 2.97 million queued records in order and intact. Measured (15:41 and
15:45, 720p): 1-1.5 ms, not the 4-6 expected from the samples (mutexes 5.2 -> 1.1 %,
memmove 10.1 -> 4.7 %, memset 2.3 -> 0):

| Castle street | before (15:03): draws, Draw Thread, GPU | after (15:45): draws, Draw Thread, GPU |
|---|---|---|
| Busiest | 4,707, 46.0 ms, 46.1 ms (19.9 fps) | 4,547, 43.4 ms, 45.0 ms (20.9 fps) |
| Lighter | 2,648, 28.2 ms, 33.3 ms | 2,941, 29.9 ms, 35.9 ms |

`bd_gpu_profile = 2`: `[gpu-hidden-by]` now marks the draws of the four lit surface
shaders that are provably opaque: base texture with alpha 1 everywhere
(`gpu/texture_alpha.h`, checked when it is loaded), material alpha 1, no vertex colours
("OPAQUE"; "OPAQUE if its vertex colours are" when those are in use). Their pixels
against the screen's tell what drawing them first, front to back or depth only, could
save (the toon shader's texture tint, c10.w, is left out of that check). The hardware's pixel shader counter in `[gpu-prims]` (26 M a frame) is not that
number: the rows add up to 4-5 M.

## Bone matrices copied natively, solid walls into the depth buffer first (2026-12-31)

**Bones.** The hottest code of the Draw Thread is a loop in `bdSceneNodeDrawSingle`
(0x82280E1C): for every skinned draw it gathers its bones' matrices, 64 bytes each,
with about 150 recompiled instructions and four `memcpy` calls a bone (15 % of the
thread's samples). `localize.py` (INSERTS) now puts `REBLUE_COPY_BONES` in front of the
loop, which copies all but the last; the loop does that one, so it leaves every
register as before. Tested against the game's own loop: 2.5 million bones, memory and
registers identical; `localize_check.py` runs the same code and finds no difference
either. No setting. Expected 4-5 ms of the busiest windows' 43-46. Measured (18:36,
720p, against 17:48 on the build before): 2-3 ms, 6 % a draw.

| Castle street | before: draws, Draw Thread, GPU | after: draws, Draw Thread, GPU |
|---|---|---|
| Busiest | 4,687, 43.8 ms, 45.6 ms (20.8 fps) | 4,660, 41.0 ms, 45.6 ms (21.5 fps) |
| Second | 4,241, 40.8 ms, 47.2 ms (20.9 fps) | 4,337, 39.3 ms, 47.5 ms (20.9 fps) |

The GPU is the longer of the two now.

**Depth first** (`bd_depth_first`, on; read at start; `gpu/depth_first.*`, plume
`Deko3DDrawDepthFirst`). At the first building draw of a pass that is certain to
replace every pixel it covers, the pass's command list is cut; the depth of that draw
and of the later ones like it is recorded into a part in front of the rest, with the
same vertex shader and data and no pixel shader. The draws themselves stay as they
were, and what one of them hides is no longer shaded. Certain means: texture alpha 1 in
every texel of every level, material alpha 1, and the vertex colours' alpha 255 in every
vertex the draw can use (read once from the buffers, at most 4,000 reads a frame, so a
new area takes a few seconds to get there). A part ends where the target changes, is
cleared or copied from, before the sun test, at a stencil draw, and at a draw that
writes depth but blends with what is behind it: with a wall drawn ahead, that draw would
blend with something else than before (found by the simulation, not by thinking). A new
part can start after it, at most 16 a list. The game leaves blending on for everything,
so characters and foliage are proven the same way, only to tell which of them blend.

First console run (18:36): nothing was drawn ahead. The check asked for all four color
channels, and the scene's draws write red, green and blue only (color write 7). A part
now has the channels of its first draw, and a draw that writes another one, or writes
depth and not all of them, ends it. `[depth-first]` also gives the reason for each
refusal now.

Second console run (19:25, 720p, every wall ahead) against the run at 18:36, in which
nothing went ahead (the same as off):

| Castle street | off: draws, GPU, scene pass | ahead: draws, GPU, scene pass | walls ahead a frame |
|---|---|---|---|
| Busiest | 4,660, 45.6 ms, 32.3 | 4,670, 45.1 ms, 31.8 | 896 (319 K vertices, 7.5 parts) |
| Second | 4,337, 47.5 ms, 32.3 | 4,249, 46.8 ms, 31.6 | 627 (226 K) |
| Lighter | 2,698, 33.3 ms, 19.9 | 2,592, 31.0 ms, 18.0 | 238 (89 K) |
| Quiet | 1,692, 24.3 ms, 12.8 | 1,624, 22.5 ms, 11.3 | 105 (44 K) |

0.5-2 ms, least where most walls are drawn twice. So since then only those go ahead
that cover enough of the screen: the rectangle around the draw's box (from its
vertices, read with their colours) has to hold `bd_depth_first_pixels` (16; 0: every
wall) pixels for each vertex, plus 250 vertices' worth for the draw itself. Which walls
go ahead never changes the picture. `[depth-first]` counts the others as "too small".

First run of that (19:58): 0 too small, so the same as above (busiest 45.7 ms at 4,706
draws, second 45.2 ms at 4,004). The box was never made: a vertex declaration's
elements are counted with their end marker, whose usage is 0, a position. Fixed here
and in the same loop of `OverwritesTarget` (`hooks/draw.cpp`); `[depth-first]` counts
walls "of unknown size".

Second run of that (20:22): 111-173 walls ahead a frame, 564-748 too small, none of
unknown size. Busiest 43.4 ms at 4,450 draws, second 47.8 ms at 4,565, lighter 36.1 ms
at 3,041: against the draws, within the runs' own spread of drawing every wall ahead
(0-2 ms better than off).

Simulated with plume's real command lists on a mock deko3d: 420 random sequences of
4,200 commands, most draws RGB only, 220,000 draws drawn ahead: every draw with the same
state as without it and the same final colours, channel by channel, and depths.

What to expect: 1-2 ms. The buildings' pixels in `[gpu-shaders]` (3,135 K) say more
overdraw than there is: a row also counts what is drawn between its draws without being
a game draw (whole-screen copies: single full-screen passes show 2 and 3 screens), and
10 alpha-tested building draws hold 1,867 K of them, two screens and 24 K. The rest is
1,268 K on a 921 K screen. Drawing ahead costs about 1.6 ms (500 draws, 150 K
vertices). `[depth-first]` every 10 s: how many draws, parts, and why others not. If it
does not pay in A/B, off.

Decided (2026-12-31): `bd_shadow_distance` stays 2.0 on the Switch too; the original
console's 1.0 is not to be the base for reaching 30 fps. Seen on the console with every
wall drawn ahead (19:25, 19:58): the picture looked right.

## Hidden parts of characters left out by the GPU (2026-12-31)

`bd_hidden_draws` (on; read at start; `gpu/hidden_draws.*`, plume `Deko3DTestDraw`).
Two thirds of `bd_toon_vs_env`'s draws keep no pixel, and most belong to characters that
are visible, so the test per object (`bd_occlusion_skip`) cannot leave them out. Per draw:

1. Every eighth frame a draw's samples are counted as it is drawn. None: it is expected
   to be hidden from then on.
2. Such a draw is first tried in a part of its own, between the walls' depth
   (`bd_depth_first`) and the pass: only its position (the same shader with its other
   outputs dropped: 8,448 -> 5,632 bytes), no depth written, a little nearer than it is
   (its shader is compiled apart), its samples counted.
3. In the pass the draw is recorded as ever, but between two writes of Maxwell's
   conditional rendering registers (0x1550-0x1558, as Mesa uses them for occlusion
   queries): the GPU skips it when the two counts around its test are equal.
4. A test that kept samples: the draw is drawn, and left alone for 60 frames.

So the earlier frames only choose what is tried, and a draw is left out only when it
fails in the same frame against depth the pass has too. deko3d has no conditional draws,
so they prove themselves first: after each part's tests the last one is drawn again,
writing nothing, under its own condition. Until 32 of those whose test kept samples drew
samples again, no draw depends on a condition; one that did not turns the feature off
until the next start. The test shaders are compiled on the console once, in the
background after the folds.

First console run (22:24, 720p): proven (388 times, none wrong), 98 % of the draws tried
were left out.

| Castle street | 18:36, neither walls nor this: draws, GPU, Draw Thread | now: draws, GPU, Draw Thread | left out a frame |
|---|---|---|---|
| Busiest | 4,660, 45.6 ms, 41.0 ms | 4,677, 42.6 ms, 43.1 ms | 567 (203 K vertices) |
| Second | 4,337, 47.5 ms, 39.3 ms | 4,396, 45.0 ms, 42.7 ms | 776 (286 K) |
| Lighter | 2,698, 33.3 ms, 26.2 ms | 2,813, 32.6 ms, 27.6 ms | 205 (74 K) |

The GPU gained, but the render thread went from ~57 to ~72 % CPU, and it takes the
cores from the Draw Thread. Its new costs: comparing all 4 KB of vertex constants for each
test (13 % of its samples) and the vertex-alpha proofs' hash map (8 %, waiting for
memory). Since then a test gets the registers that changed since the one before
(`UploadState::deltaSide`), and both tables are flat with a 64-byte line an entry. And 32
parts a list instead of 16: the limit was reached, 200-320 draws a frame were not tried.

Second console run (23:14, 720p, with those changes and the capture loop put back):

| Castle street | 22:24: draws, fps, GPU, Draw Thread, render thread CPU | 23:14 |
|---|---|---|
| Busiest | 4,677, 21.1, 42.6 ms, 43.1 ms, 33.5 ms | 4,662, 21.4, 42.9 ms, 42.1 ms, 29.5 ms |
| Second | 4,396, 21.1, 45.0 ms, 42.7 ms, 31.2 ms | 4,079, 22.6, 43.5 ms, 37.7 ms, 24.7 ms |

The render thread is back near where it was without this (27.1 and 26.0 ms at 20:22;
the register compare 13 -> 1.7 % of its samples), the Draw Thread only 1 ms better in the
busiest spot at the same number of draws. 728-738 draws a frame are left out, ~53 not
tried. Conditions proven 441 times, none wrong.

Simulated like the walls (210 sequences, 18,000 tests, 1,800 draws skipped): same final
colours and depths; with the condition turned round the simulation notices. `[hidden-
draws]` every 10 s. Not measured on the console; hoped for: ~2 ms of GPU.

## Constant capture without branches: tried, taken out (2026-12-31)

`CaptureDeltaConstants` (9 % of the Draw Thread's samples) looks at a skinned draw's ~200
marked registers one by one, with a branch on whether each changed. A version without
that branch (four at a time skipped when all are the same, otherwise each written to the
next free place, which only moves on when it differed) gave the same output on 9 million
registers, but on the console its share went from 9 to 13 % (22:24): it stores every
register twice, changed or not. Back to the loop with the branch; its statistic is no
longer a locked update.

## Depth of field off by default, and then really off (2026-12-31)

`bd_dof_strength = 0` only took the blur out of the picture: the run at 23:18 made as
many full-screen passes as the one before with 1.0 (4.0 a frame, 6.0-6.6 ms) and the GPU
was as slow. The post chain (`sub_8221B1D8`) made its five blurred copies and the
full-screen pass all the same (2.2 ms for that pass alone, `f6ff1bed057e0fc4` in
`[gpu-shaders]`, about 3 with the rest). At 0 that shader ends in the scene texture it
reads, unchanged, and its result is resolved into the same texture. Now
`bdDOFEnabledHook` (0x8221B25C) answers the chain's own test of whether the effect is on
with no when the strength is 0, as in a scene that has none. The Switch starts at 0 (the
user's choice); the slider is in the options, Graphics, Depth of Field, and acts at once.

The bloom's composite (`620b403bcbbf1b98`) had the picture before it copied into its
target each frame although it writes every pixel: its quad comes from a vertex buffer,
and `OverwritesTarget` only knew quads that a draw brings along. It now reads that buffer
(four vertices). `[target-copies]`: "into fresh targets" 3.0 -> 2.0 a frame, "left out" 1.

Not wanted: `bd_shadow_update_interval` above 1 (shadows have to be drawn every frame).
Measured (23:53 against 23:19, 720p, strength 0 in both, so the same picture):

| Castle street | before: draws, fps, GPU, Draw Thread | passes left out |
|---|---|---|
| Busiest | 4,635, 21.4, 44.3 ms, 41.7 ms | 4,582, 21.7, 40.5 ms, 41.7 ms |
| Second | 3,734, 23.8, 41.4 ms, 34.3 ms | 3,632, 25.2, 37.4 ms, 35.1 ms |
| Lighter | 2,199, 29.8, 26.6 ms, 22.1 ms | 2,110, 29.9, 22.9 ms, 22.0 ms |
| Quiet | 1,498, 30.0, 22.4 ms, 16.0 ms | 1,472, 30.0, 19.5 ms, 16.4 ms |

3-4 ms of GPU; full-screen passes 4.0 -> 2.8 a frame. In the busiest spot the Draw Thread is
the longer of the two now. The bloom's copy went as well (3.0 -> 2.0 into fresh targets) but
with the blur, not by `OverwritesTarget`: "left out" stayed 0.

## The state's lock kept between records, the node walk prefetched (2026-12-31)

**One lock for many records** (`gpu/state_mutex.h`). The render thread spent ~12 % of its
samples (23:14 and 23:18 runs) locking and unlocking `VideoState::mutex`: a draw and each
of the seven or so state records before it. Now those records (`rq::RunKept`, the draws,
the constants) leave it locked for the next one. Before each record the thread looks
whether another thread is waiting for it and gives it back then, as it does before any
other kind of record and at the end of a batch. Records of that kind may only use
`BatchLock`, or nothing of this lock: a plain lock would wait for itself. Host test:
four threads against a random mix of records, also under ThreadSanitizer, never two
inside, none lost. Expected 2-3 ms of the render thread's 29 at the busiest spot; the
Draw Thread only gets what the shared cores give back.

**The walk over the model trees** (`bdSceneNodeCullTraverse`, 9-10 % of the Draw Thread):
58 % of its samples wait for loads, the largest for a node reached through the one before
it. `draw_prefetch::Walk` (a line `localize.py` inserts) asks for the node six further on
in the last frame's walk, its mesh's bounds and its matrix. Prefetch instructions only:
`bd_draw_prefetch = false` leaves it out too. `[draw-prefetch]` ends with the nodes a
frame and how many were where the last frame had them. At most ~2 ms.

`bdSceneNodeDrawSingle` (17 %) was looked at for a version by hand: 6,900 instructions,
its samples spread thin over them (half are waits for guest loads, the largest group the
bone matrices, 21 %; register moves to the context only 8 %). No single loop is left to
rewrite, so it stays a machine copy. Not measured yet.

## A frame's last draws sent with the frame, fewer waits and wakes (2026-12-31)

Busiest castle spot after the blur went: GPU 40.5 ms, Draw Thread 41.7, so the Draw Thread
sets the frame. Its call stacks (three runs, 20-27 fps) showed three costs of the render
queue itself:

- **The end of a frame was left behind.** The queue sends a batch every 64 draws; nothing
  sent the rest when the game's drawing thread was done with the frame. `D3DDevice_Swap`
  runs on the Main Thread and can only send that thread's own batch, so up to 63 draws (the
  end of the 2D layer, the last composite) and the state after them went out with the first
  wait of the next frame, after the picture had been shown: one frame later than with
  `bd_render_thread = false`. `rq::EndFrame()` in `D3DDevice_ReleaseThreadOwnership`, the
  thread's last call of a frame, sends them.
- **Two of its waits for the render thread** (1.56 ms a frame with the Main Thread's one).
  `D3DTexture_GetSurfaceLevel` makes a guest struct from a heap with its own lock: no wait.
  `D3DQuery_GetData` (the sun's share, for the lens flare) needs the render thread to have
  come to the last query's begin, where the count changes, not to have finished: two
  counters, the same value as before.
- **Wakes.** 2.7 % of the stacks stand in `notify_one`: the render thread has emptied the
  queue and sleeps before the next batch comes, so each one costs a system call. 128 draws
  or 160 KB a batch (64 and 64 before; the skinned draws' bones filled 64 KB in ~30 draws).

`[render-queue]` now counts the batches a frame too. Expected: ~2 ms of the Draw Thread's
frame.

Measured (2027-01-01 09:05 against 23:53, 720p; this, the kept lock and the node walk of the
two sections before, all in one build):

| Castle street | 23:53: draws, fps, GPU, Draw Thread | 09:05 |
|---|---|---|
| Busiest | 4,582, 21.7, 40.5 ms, 41.7 ms | 4,610, 21.8, 40.2 ms, 41.1 ms |
| Second | 3,632, 25.2, 37.4 ms, 35.1 ms | 3,963, 24.2, 39.6 ms, 36.2 ms |
| Lighter | 2,110, 29.9, 22.9 ms, 22.0 ms | 2,247, 29.9, 24.0 ms, 21.9 ms |
| Quiet | 1,472, 30.0, 19.5 ms, 16.4 ms | 1,526, 30.0, 19.6 ms, 15.7 ms |

Far less than the 3-4 ms hoped for: 2 to 6 % a draw. Each did what it was for: the locks went
from ~1.5 ms a frame of the render thread to nothing, the Draw Thread's two waits are gone, 98.9 %
of 14,708 nodes are where the last frame had them. But the wait for the end of the frame moved to
the Main Thread's `D3DDevice_Swap` (0.9 a frame, 1.22 ms with the other one), while the Draw Thread
waits for that thread (4.3 -> 4.8 ms).
Open: Present on the render thread (~2 ms of that). It needs every release of a resource to go
through the queue, or it is freed with no fence covering it (`RetireSlot`).

With a new PGO profile (recorded and built 2027-01-01, run 10:21, 720p), the same street:
21.7 fps, GPU 40.1 ms, Draw Thread 41.5 at 4,665 draws; 24.4, 39.2, 35.8 at 3,865; 29.7, 24.3,
22.0 at 2,205. No change: the same time a draw as with the old profile (8.9 us).

The usual route against 1.3.6 (log of 2026-11-23, 540p; 720p now, 1.8 times the pixels):

| | 1.3.6, 540p: fps, GPU, Draw Thread, Main Thread's update | now, 720p |
|---|---|---|
| Castle street, busiest | 19.8, 48.9 ms, 45.0 ms, 29.5 ms | 21.7, 40.1 ms, 41.5 ms, 22.8 ms |
| Castle street, second | 18.7, 52.9 ms, 43.8 ms, 32.7 ms | 24.4, 39.2 ms, 35.8 ms, 23.7 ms |
| The field with ~1,300 objects | 20.8, 29.6 ms, 38.2 ms, 27.5 ms | 22.2, 35.1 ms, 35.7 ms, 27.6 ms |

A shader compile of more than 10 s (`uam_stuck_b1248ba4f030b715`) ran in the background with no
frame waiting for it.

The same route at 540p (10:31, same build), against the same 1.3.6 log (07ac211, 540p; depth of
field on there, off now):

| | 1.3.6: fps, GPU, Draw Thread, update | now |
|---|---|---|
| Castle street, busiest | 19.8, 48.9 ms, 45.0 ms, 29.5 ms | 21.9, 31.8 ms, 40.3 ms, 21.8 ms |
| Castle street, second | 18.7, 52.9 ms, 43.8 ms, 32.7 ms | 23.7, 31.1 ms, 37.8 ms, 23.2 ms |
| The field with ~1,300 objects | 20.8, 29.6 ms, 38.2 ms, 27.5 ms | 23.1, 22.3 ms, 33.3 ms, 27.8 ms |
| Mean of the route's windows | 26.2 fps, GPU 27.7 ms | 30.9 fps, GPU 17.7 ms |

The castle street is as fast at 720p (21.7, 24.4) as at 540p: the Draw Thread and the hand-over
set the frame there. At 720p the route's mean is 28.2 fps.

## Upstream again: all fixes up to 1.6.0, and the 1.7.0 development branch (2027-01-01)

Base: 1.3.1 (85aae68). Read: commit messages of everything to `09fe620`, the code of
the ones below. What was taken is in the next section.

- Crash fixes we lacked (taken): `04b8452` (an event actor released after the character it
  borrowed was destroyed, upstream issue #155) and `d4b183b` (walking the children of a
  released event, #158; frame interpolation code only). The addresses of the first exist
  here unchanged. Not shown to be the Undersea Caverns crash.
- `1e8ef26`, no plane reflection while nothing visible reads it: the castle street
  draws one every second frame with ~30 objects in it, so little there; could help where
  water is near but hidden. Needs an occlusion query around the draws that read it.
- `caa4ceb`, `a4d280e`, particles joined in strips and left out off screen: the particle
  draws are under 0.1 % of the Draw Thread in the slow windows. For battles, if at all.
- `614d3fa`, native sphere test: not in the profiles of the slow windows.
- `d527722`, `a3e9cf7`, `106fcf6`, `e7b583f`, `46da24c`: repeated state, constants,
  pipeline binds and registry lookups skipped. Done here in our own way.

## Version 1.4.0: what came over from upstream's 1.4 to 1.6 (2027-01-01)

A full merge was tried in a copy: 74 conflicts in re:Blue, 99 in the SDK (1.6.0 needs
ReXGlue 0.15, which moved or rewrote most of what the Switch layer sits on). So the base
stays 1.3.1 and these came over by hand:

| Upstream | Here |
|---|---|
| `04b8452` | `bdCharaConstructedHook`, `bdCharaDestroyedHook`, `bdEventActorReleaseDestroyedHook` (`config/hooks/iss_event.toml`, `engine/chara.cpp`): an event actor whose borrowed character is already destroyed is released without writing to it. Logs `[event] actor ... released after its character ... was destroyed` when it happens |
| `d4b183b` | `frame_interp.cpp`: the children of a released event are not walked |
| `afe0b7b` | `config/functions.toml`: the `__finally` parts of `crt_write` and the three heap functions share their caller's registers. They ran with r30 and r31 zero, so the C library's `_write` unlocked file 0 and not the file it had locked. The heap ones are replaced by the SDK's and never run |
| `7ed2424` | `input_sources.cpp`: one round deadzone for the left stick, from its raw values |
| `76d0674` | `hooks/tweaks.cpp`: what the bloom and reflection hooks remember by address starts over at a stage load and unload |
| `39b3f33`, `d66fd5d` | `vfs`: a cached read keeps the revision of its own snapshot; a stored record larger than its bytes is refused |
| `3ebff8b`, `085c95d`, `32607c5`, `ca65c0a` | settings menu: a fresh layout at each opening, sounds, slider ends |

Looked at and not needed: `82dccde` (acquire only for a frame that presents: done here in
November), `6897a8c` (full-screen views at the render size: `ScaleDesignDims` does it),
`ddb8730` (loading screen: the fade is tested here), `8c33523`, `8ee0004`, `4e76406`
(host scaling, not in this base), `ec95e19`, `dfd88f8`, `e0e8533` (console output or the
same offsets).

The code generator was run on both configs: outside the functions above only the names of
`crt_write` and the `__finally` parts change, and no function moves to another file, so
the PGO profile stays valid.
