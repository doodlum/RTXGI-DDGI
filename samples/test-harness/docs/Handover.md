# Handover: software ray traced DDGI

State of the work on 2026-12-20, written when it was moved from a Mac to a Windows machine.

**Read in this order:**

1. This file: what state things are in and what to do next.
2. [GameIntegration.md](GameIntegration.md): the design for a Direct3D 11 game integration, with every claim
   marked built, measured, or design only. Its section 9 opens with a note on which numbers are stale.
3. [SoftwareGI.md](SoftwareGI.md): earlier experiments (voxel caches, proxies). Background only; where the
   two disagree, GameIntegration.md is current.

## The goal

Software ray traced DDGI that is ready to integrate into large, dynamic game worlds (Skyrim, Fallout 4):

- designs written down and attacked by reviewer agents in rounds until they agree with the design, the code
  and the numbers;
- optimised and responsive to a moving world, close to hardware ray tracing in quality;
- **Direct3D 11.0 features only on the required path**; Direct3D 12 paths optional.

**The goal is not met.** The reviewers have not agreed (see "Reviews" below), GameIntegration.md's timing
tables are stale, and nothing has run on a Direct3D 11 device. The Windows session below supersedes the
items it covers in the rest of this file.

## Windows session, 2026-12-20 (RTX GPU, Direct3D 12, MSVC)

Built and run on Windows. Runs go through `tools\tests\guard.ps1 -Config <name> -Frames <n> -Out <dir>`,
images through `tools\tests\imgdiff.ps1 a.png b.png`.

**Checks now done:**

- **FXC**: all nine Direct3D 11 path shaders compile with FXC as `cs_5_0` and need no feature beyond
  Direct3D 11.0. Two fixes were needed: `|=` on `bool` in `ProbeBlendingCS.hlsl` (now `x = x || ...`), and
  the `SW_CASCADE_FETCH` macro chain in `ProbeTraceCS_DX11.hlsl` (now three functions with an unrolled
  cascade loop).
- **Leak check** (`x-k-*`): software against hardware within 0.6% mean luminance; half-length rays no
  different from full length.
- **Sponza, software against hardware** (frame 900): mean absolute difference 0.95 of 255, p95 3, 0.32% of
  pixels over 16, mean luminance 48.9 against 48.8.

**Open-world scenes** (median over frames 300–1000; probe trace from GPU timestamps):

| Scene | Software trace | Hardware trace | Notes |
| --- | --- | --- | --- |
| Sponza (`s-lod` / `s-dxr`) | 1.04 ms | 0.67 ms | |
| 20,000 boxes (`d-20k`) | 1.56 ms | 0.70 ms | 2 cells, top level 0.25 ms on the CPU |
| 200,000 boxes in one Sponza (`d-200k`) | 4.1 ms | | CPU frame 33–35 ms (the harness's raster); before the budget: 107 ms frames, 47 ms top level, arena full |
| 100 Sponzas + 200,000 boxes (`w-200k`) | 2.7 ms | | 124 cells; the harness's own raster of 200k objects makes the frame CPU bound (about 37 ms) |

**Walking** (`RTXGI_CAMERA_WALK=300`, `RTXGI_CAMERA_WALK_AMP=80`, 3000 frames, every frame timed with
`RTXGI_LOG_SLOW_FRAME`): `d-20k` software max 9.4 ms against 7.7–9.2 ms for hardware, no frame over twice
the median (before: max 19.5 ms, 20 frames over twice the median). `w-200k` and `d-200k`: no frame over twice
the median.

**What changed, and why:**

| Change | Why | Result |
| --- | --- | --- |
| Size budget on the cut (`cutMaxTris`, 3/5 of the arena): the smallest-on-screen instances beyond it are culled | Dense scenes overflowed the arena; overflowed instances went to the top level one by one | `d-200k` 107 ms to 33–35 ms frames (the rest is the harness's raster), no omissions |
| Cells split by level when over a quarter of the arena (with hysteresis) | One cell held too much to rebuild | `d-200k`/`w-200k` build without "no room" |
| An instance stays culled until its cell takes it in | Each un-cull put it on the top level for a frame: about 10,000 instances in a storm | Frame thread under 1.5 ms while walking |
| Pooled, persistently mapped upload buffers | A new upload heap per snapshot | Apply 0.3–0.8 ms |
| Proxy bake in 16k-triangle chunks over frames | One bake dispatch stalled the GPU | Its first dispatch no longer near the GPU timeout (see "The load frames" below) |
| **Cell BVHs built on one thread each** (`tree.settings.enableThreading = false`) | tinybvh's pool (a thread per core) filled every core for each build, and the frame and the driver waited: the hitches while moving. Lowering the pool threads' priority did not help | Walk hitches gone. A full rebuild of a few large cells takes longer in the background (`d-20k`: about 240 ms against 70) |

**Tried and dropped** (measured, then reverted):

- A 4-wide top level: slower everywhere (pile 3.55 against 3.27 ms, `d-20k` 2.25 against 1.57, `d-200k`
  10–16 against 8.6).
- A SAH top level: `d-20k` trace 1.70 against 1.59 ms, three times the CPU time.
- Splitting cells at 1/16 of the arena: 36 cells, `d-20k` 1.89 ms.
- A GPU cell builder was considered and not pursued: the CPU builds no longer hitch, and the spatial-split
  builds trace faster than LBVH/PLOC trees would.
- A voxel 64-tree (after dubiousconst282/VoxelRT) was read, not built: its own benchmarks put it roughly on
  par with its BVH, and the simplified triangles here are not voxel-shaped.

**Timing switches added:** `RTXGI_LOG_SLOW=<ms>` (frame-thread phases of slow frames, `d3d12-slow.txt`) and
`RTXGI_LOG_SLOW_FRAME=<ms>` (whole-frame phases with the main thread's CPU cycles, `frame-slow.txt`). The log
line for frames now gives p50/p95/p99/max on every path.

### Second round (same day): the full measurement list, teleports, the top level

The whole of `finalbatch2.sh`, ported (`tools\tests\final.ps1`, output kept in its run folders under
`out/tests/final`). Each value is the upper median of the log's per-100-frame GPU timestamp averages from frame
300 to the run's end (5 to 8 of them; 3 to 4 for the 600-frame light runs), with a screenshot at frame 900. The
table was taken **before** the top-level and teleport changes below; the one row they affect is re-measured
after them in brackets. `-ac` the probe schedule, `-h` half-length rays:

| Scene | Software trace | Hardware trace | Software GPU frame | Hardware GPU frame |
| --- | --- | --- | --- | --- |
| Sponza | 1.04 | 0.67 | 2.82 | 2.20 |
| Sponza, schedule | 0.15 | 0.22 | 1.72 | 1.56 |
| Sponza, half-length rays | 1.09 | 0.81 | 2.87 | 2.36 |
| 100 Sponzas | 1.92 | 1.18 | 10.18 | 9.20 |
| 100 Sponzas, schedule | 0.20 | 0.29 | 8.23 | 8.03 |
| 100 Sponzas, turned at random / 45° | 2.12 / 2.44 | 1.35 / 1.45 | 10.39 / 10.74 | 9.37 / 9.29 |
| The pile | 3.27 | 1.30 | 11.52 | 9.53 |
| The pile, schedule | 0.27 | 0.28 | 8.26 | 8.21 |
| 20,000 boxes | 1.57 | 0.70 | 3.80 | 2.72 |
| 20,000 boxes, schedule | 0.18 | 0.22 | 2.25 | 2.02 |
| 20,000 boxes, turned | 2.04 | 0.71 | 4.29 | 2.75 |
| 20,000 boxes: static / 17,600 moving | 1.34 / 2.17 (1.97 after) | | 3.37 / 4.80 | |
| Alpha modes `a-0`…`a-3` | 1.90–2.03 | | 10.2–10.3 | |
| Sponza, 32 lights | 1.21 | 0.88 | 14.09 | 4.74 |

With the schedule on (the intended setting) the software trace costs the same as hardware or less. The 32-light GPU frame
is the harness's own screen shadows (G-buffer pass 11.9 against 2.9 ms: a shadow ray per light per pixel
through the compute tracer), not DDGI; a game draws its own direct shadows.

**Images, software against hardware** (every comparison: `out/tests/image-results.txt`). With the indirect light only (`RTXGI_SHOW_INDIRECT=1`): Sponza 0.2%
in mean luminance, 20,000 boxes 0.5%, turned 0.5%, the pile 0.3% and 0.1% (its two cameras), no pixel over 16 in the
box scenes. Full frames match as well for Sponza and 100 Sponzas (0.32% of pixels over 16), but not for the
box scenes (11% brighter, 36% turned): the software path's *screen* sun shadows trace the simplified proxy, which is
Sponza alone, so the boxes cast no screen shadow there. In the pile both cameras stand inside overlapping
buildings, which the hardware path's G-buffer hits and the software path's raster clips. Half-length rays:
0.5% (Sponza), 0.6% (100 Sponzas). Objects waking now against slowly: 0.9%.

**Moving world** (every frame timed). On the 100 Sponzas scenes the frame times alternate between about 1 ms
and 16–20 ms (the pacing of presents), so a single frame against the median says little: the test is on
pairs of frames (`tools\tests\pairs.ps1`: frame i + i+1 against the median pair). Resting clutter, its walk, 17,600 moving
boxes, the 100 Sponzas walk, the streaming walk, the 200k walk, the 100,000-mover overflow and both teleports
without screenshots: no pair over twice the median pair, nor over 1.5 times. `d-20k` and `d-20k-mov` walks
(latest build): no pair over twice; 6 and 9 over 1.5 times (hardware `d-20k`: 0 to 2 in its runs). The world-change call (`s-lod-ac`, `RTXGI_WORLD_CHANGE=400`; `out/tests/world3`): no pair over twice the median without screenshots (2 over 1.5 times); with a screenshot every second frame from frame 398, 12 over twice. The image settles by frame 404 (frame 402 -10.6%, 404 -1.1% against the last; `image-results.txt`), as before the teleport change (`v-world-ac`: 402 -6.2%, 404 -0.3%). The hardware control has 41 pairs over 1.5 times with no world change at all: on this small scene that threshold is noise. (The hardware path has no world-change call; its run is a control only.) A first rerun found that the teleport change had broken the call: a world change leaves the camera where it was, so no snapshot started and the cascades stayed held. A pending jump now starts one.

**Changes in this round:**

| Change | Why | Result |
| --- | --- | --- |
| A teleport no longer waits for the new place's cut on its frame. The cascades stay at the old place (traced with its cut) until a snapshot started since the jump is up, then snap and clear as before | The wait was a 45 ms frame with 100 Sponzas | Teleport, no screenshots: no frame over twice the median (max 23.7 ms full update, 25.1 ms schedule; the jump frame was 47–55 ms). The image settles at frame 404 (4 after the jump) against 402 before the change (schedule on; no full-update run before it took screenshots): two frames later, the one between brighter (36% full update, 15% schedule) |
| Top level: above 2,048 items, built in Morton order (LBVH splits, bounds bottom up); below, the median split over a compact copy | The median split rescanned every item at every level through an index into 100-byte items | 17,600 moving: 6.6 to 2.5 ms a frame; 65,536: 34 to 10.4 ms (and that scene's trace 9.75 to 4.7–5.9 ms). The Morton tree was looser for few items (`d-20k` 1.56 to 1.73 ms), hence the threshold |

**Investigated and left:**

- *The load frames.* Per-phase and per-pass logs of the first frames (`RTXGI_LOG_SLOW_FRAME`,
  `RTXGI_LOG_FIRST_FRAMES`, `out/tests/load2`, `load11`) showed, and the fixes:
  - Frame 45: 116 ms of main-thread CPU, the first proxy BVH (63–80 ms) and its triangles from the baked
    vertices. **Fixed:** built on a worker thread (`BuildProxyFirst`, proxy state 3). The first cluster cut is no
    longer waited for either; until it is up the probe rays trace the proxy or the full BVH.
  - The proxy bake's chunks cost 3 to 52 ms of GPU each (frames 14–38), not by their triangle count: a thread per
    triangle, and one large triangle (32 x 32 points, two rays each, in a row) set a chunk's time. Smaller chunks
    did not help. **Fixed:** a group of 64 threads per triangle splits its grid, summed in groupshared memory
    (`ProxyBakeRGS.hlsl`): about 1–7 ms a frame from frame 6 on (frame 4 up to 28).
  - The cluster attribute bake, one dispatch over all the cells' vertices (about 80–100 ms of frame 2: `load11`
    against `load13`, `load2` against `load5`), had the same
    shape (a thread per vertex). **Fixed:** 64 threads per vertex (`ClusterBakeRGS.hlsl`), over 8 frames; the
    first cut waits for it.
  - Tried and reverted: one attribute row a frame (the first cut waited 500 frames with 20,000 boxes), smaller
    proxy chunks for the coarser levels (the bake ran to frame ~550).
  After (`out/tests/load14`), worst load frame: Sponza 164 ms (was 258–343), `d-20k` 172–205 (two runs, `load14`,
  `load15`; was 277–381), `w-200k` 233 (was 309–422); one run each otherwise, and frame 2's GPU work varies by
  about 20% between runs. All frame 2: the first frame's GPU work (its probe trace 77–137 ms; hardware's frame 2 is 62 ms,
  with a 29 ms probe trace). Then frame 1 (88–182 ms, software; about 50–140 of it CPU, the scene's setup) and about
  20–50 ms at frames 104–108 (Sponza and `d-20k`). From frame 150 on, Sponza and `d-20k` have no frame over 15 ms. Images at frame 900 are unchanged for Sponza and `d-20k`
  (`image-results.txt`: 0.00 mean abs against before; `w-200k` not compared). The rest belongs behind a loading screen.
- *The trace against hardware* (`d-20k`, 1.57 against 0.70 ms): with no direct light or probe irradiance
  (`RTXGI_SW_PROFILE=3`) the software trace is still 1.10 ms; with nothing moving, 1.34 ms. Per trace
  (`RTXGI_SW_STATS`, `out/tests/stats1` and `stat3`): 8.2 top-level nodes, 6.0 CWBVH8 nodes, 3.0 triangles;
  with nothing moving 1.2 top-level nodes and the same CWBVH8 work. So the moving instances' top level is
  about 0.25 ms of it and the rest is most likely the cells' traversal in a compute shader against RT cores;
  no measurement isolates the cells' traversal alone. The stack size changes nothing (12, 24, 48 entries:
  1.58–1.61 ms), and the 4-wide and SAH top levels were slower (above).

**Switch added:** `RTXGI_SHOW_INDIRECT=1` (indirect light only, for image comparisons).

GameIntegration.md section 9.0 now holds these numbers; its 9.1–9.15 are the Mac runs, kept as history.

## What works

Run in the harness on macOS through Apple's Game Porting Toolkit:

- Probe rays traced in a compute shader through a two-level structure: cells of objects at rest (cluster
  level-of-detail cuts, CWBVH8) and prebuilt BLASes for objects that move.
- Objects that wake, rest, stream in and out, with no rebuild on the frame thread; cells rebuilt lazily on
  worker threads.
- Five camera-centred probe cascades, a prioritised probe schedule with a hit cache (on by default).
- Hit shading without textures (albedo, alpha coverage, emissive and normals baked per triangle).
- RTXGI's blending, relocation and classification shaders restructured to follow Direct3D 11.0 rules
  (`RTXGI_DDGI_SM50`), and a standalone reference trace shader with fixed registers
  (`shaders/dx11/ProbeTraceCS_DX11.hlsl`).
- Teleports and an explicit "world changed" call.
- Scenes used: Sponza, 100 Sponzas, an overlapping pile of 100, 20,000 and 200,000 scattered boxes.

The default configuration to look at is `config/sponza-cascades.ini`.

## What changed in the last day, and how far each change was checked

| Change | Checked | Not checked |
| --- | --- | --- |
| Bounce light at a hit from all cascades | Sponza renders correctly | Against hardware outdoors; cost with the schedule on |
| Far field: a ray that ends without a hit takes the coarser cascades' light | Sponza renders correctly; sky-only view of an enclosed aisle is dark, as it should be | **No leak comparison was made**; cost with the schedule on |
| Far field counts only active probes (rays into open sky returned black before) | Compiles; Sponza renders | Any image comparison; cost |
| One shadow ray for all local lights | Image matches a ray per light with 32 lights (mean 0.2 of 255) | Cost |
| Teleport with the schedule on: probes restart, cascades snap | 40,960 new traces per jump, both directions; image settles within 2 frames in one test | Teleport then keep walking: comparison **inconclusive** (GameIntegration.md 9.11) |
| Scroll offsets folded after a snap; resets before the jump frame's rays | Runs | Its effect in an image |
| Frame thread no longer looks at every object each frame | 200,000 objects: 8 ms to 0.6–1.3 ms per frame | Top-level capacity overflow test (`x-d-200k-over`) not run |
| `ddgi.cascades.rayLength` (shorter rays; default 1, unchanged behaviour) | Builds | **Everything.** Do not turn it down until the leak check and the hardware comparison are clean |
| Sky and miss radiance clamped to 1 | Builds, runs | |

A full probe update became 16–40% dearer on both the hardware and software paths with the far field
(GameIntegration.md 9.14). What a frame pays with the schedule on has not been re-measured.

## What to do next, in order

Items 1, 2 and 4 are done (see the Windows session above); 3 is done for the open-world scenes and Sponza,
not for the rest of `finalbatch2.sh`.

1. **Build on Windows** (below) and run `config/sponza-cascades.ini`. The Windows build has not been
   attempted with these changes; expect fix-ups.
2. **Run `tools\check-fxc.bat`** from a Developer Command Prompt. It compiles the nine Direct3D 11 path
   shaders with FXC as `cs_5_0` and looks for feature flags a Direct3D 11.0 device lacks. It has never been
   run; FXC may reject things or take very long on the traversal loops. This is the largest open item.
3. **Re-run every measurement** (GameIntegration.md sections 9.2 to 9.10 are from before the shading
   changes). `tools/tests/finalbatch2.sh` is the full list of runs; see "Tests" below. On Windows GPU
   timestamps work, so the 4-and-8-repeat method is not needed: read the DDGI trace timing directly.
4. **Run the leak check** for the far field and for half-length rays: the eight `config/x-k-*.ini` files
   (sky as the only light, camera in an enclosed Sponza aisle; `s`/`w` = Sponza/100 Sponzas, `lod`/`dxr` =
   software/hardware, `-h` = half-length rays). Compare full against half length, and software against
   hardware. Any extra light in the enclosed area is a leak.
5. **Look at the teleport-then-walk result** (9.11): run the same walk twice with no teleport to get a
   baseline, then compare.
6. **Update GameIntegration.md** with the new numbers and remove the status note at the top of section 9.
7. **Review round 4**: design, code and numbers reviewers on the updated document and code. Round 3's
   fixes are unreviewed.
8. Only then: a Direct3D 11 backend for the SDK and a real game integration (GameIntegration.md section 10
   lists what is unwritten).

## Building

**Dependencies not in the repository:**

- Submodules: `git submodule update --init --recursive` (glfw, imgui, tinygltf, Vulkan-Headers, tinybvh,
  meshoptimizer).
- Sponza: the Khronos glTF sample (`Sponza.gltf`, `Sponza.bin` and its textures) into
  `samples/test-harness/data/gltf/sponza/`. It is ignored by git.
- Optional: AMD FidelityFX SDK 1.1.4 cloned into `thirdparty/FidelityFX-SDK` enables an earlier Brixelizer
  experiment on Windows. Not needed.

**Windows:** the project's ordinary CMake build (see the repository README). `rtxgi-sdk/include/rtxgi/D3D12Compat.h`
and the `cmake/mingw*` files exist for the Mac cross build and should be inert under MSVC; this is untested.

**macOS** (how everything so far was built and run): cross build with MinGW-w64 and clang
(`cmake -B out/macos -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/mingw-w64-x86_64.cmake`, then
`cmake --build out/macos`), run with `./run-macos.sh <config>` through the Game Porting Toolkit. Shaders
are compiled by DXC when the app starts, not by the build; a shader error shows a retry box and the text is
in the app's output.

## Tests

`tools/tests/` holds the scripts used on the Mac. They are zsh and assume the Game Porting Toolkit; on
Windows they need porting (PowerShell), but they document exactly what was run.

| Script | What it does |
| --- | --- |
| `guard.sh <config> <out dir> [max GB]` | One run: stops at frame 1000, on a memory limit, or when no frame is logged for a while (a hang or a black window). Copies the log and screenshots |
| `bench4.sh <mode>…` | Mean frame time over frames 400–1000 for `config/x-<mode>.ini`, once per value in `REPS` (trace passes per frame) |
| `finalbatch2.sh` | The whole measurement list: timings, cost split, lights, moving-world runs, teleports, scale, images |
| `imgdiff.py a.png b.png` | Mean absolute difference, luminance, share of pixels over 16 (UI area excluded) |
| `dyn.py <log>…` | Ranges over the 100-frame windows of a log: snapshots, rebuilds, uploads, frame-thread time |
| `stat.py <image>` | Decodes the traversal-cost debug view |
| `../check-sm50.sh` | Compiles the nine Direct3D 11 path shaders as `cs_5_0` with vkd3d-compiler (not FXC) |
| `../check-fxc.bat` | The same with FXC, for Windows. Never run |

Environment variables the harness reads for tests:

| Variable | Effect |
| --- | --- |
| `RTXGI_TRACE_REPEAT=<n>`, `RTXGI_RT_ONLY_COPIES=1` | Repeat the probe trace pass n times a frame (timing by difference) |
| `RTXGI_SCREENSHOT_SEQ="<frame> <step> <count>"` | Screenshots at those frames |
| `RTXGI_CAMERA_WALK=<frames>`, `RTXGI_CAMERA_WALK_AMP=<m>` | Camera walks back and forth along x |
| `RTXGI_CAMERA_JUMP="<frame> <metres>"` | Teleport along x at that frame, back 200 frames later |
| `RTXGI_WORLD_CHANGE=<frame>` | The "world changed" call at that frame |
| `RTXGI_TEST_LIGHTS=<n>`, `RTXGI_LIGHTS_ALL=1` | n point lights; a shadow ray per light instead of one for all |
| `RTXGI_SW_PROFILE=<bits>` | Timing only: bit 0 no direct light, bit 1 no probe irradiance |
| `RTXGI_DDGI_SM50=0` | The SDK's original update shaders instead of the Direct3D 11.0 rules ones |
| `RTXGI_DX11_REF_CHECK=1` | Compile the nine Direct3D 11 path shaders with DXC at start and log the result |
| `RTXGI_RT_VIEW=<n>`, `RTXGI_CLUSTER_ERROR=<e>` | Debug view; level-of-detail error |

`config/x-*.ini` are the test configurations (`s` Sponza, `w` 100 Sponzas, `d` clutter, `a` alpha modes,
`k` leak check; `lod` software, `dxr` hardware, `tex` the optional Direct3D 12 textured path; `-ac` schedule
on; `-h` half-length rays; `-ov` the pile; `-rr`/`-r45` rotated).

Things learned the hard way:

- **One GPU app at a time.** Two at once froze the Mac.
- **Keyboard and mouse reach the harness window.** A run in which the window had focus while someone typed
  ended with the camera somewhere else. Re-run anything that looks impossible.
- Under the Game Porting Toolkit GPU timestamps return 0 and frame intervals are bimodal, hence the
  repeat-and-subtract timing and the frame-thread CPU timers in the log. Neither workaround is needed on
  Windows.
- A NaN or infinite ray can hang traversal; the trace shaders test for it.
- vkd3d-compiler crashes or takes minutes on some valid HLSL. After changing a Direct3D 11 path shader, run
  `check-sm50.sh`.

## Reviews

Reviewer agents (design, code, numbers) attack the document and code in rounds; each must answer AGREE or
DISAGREE with blocking findings. History is in GameIntegration.md section 12.

| Round | Design | Code | Numbers |
| --- | --- | --- | --- |
| 1 | Disagreed | Disagreed | Disagreed |
| 2 | **Disagreed** (six blocking points; four were real code problems, since fixed) | Agreed | No result recorded |
| 3 | Not run | **Disagreed** (three blocking bugs, since fixed; fixes unreviewed) | Not run |
| 4 (Windows, code only) | Not run | **Agreed**, no blocking bugs; one minor fixed (the budget cull kept only a prefix, so one oversized mesh could cull everything) | Not run |

Still open from round 2's design review: the Direct3D 11 check cannot detect the rules it stands for (no
FXC, no device), and several measurements it asked for are in `finalbatch2.sh` but not yet run.

## Where the code is

| Area | Files |
| --- | --- |
| Cells, snapshots, arena, live words | `src/ClusterBVH_D3D12.cpp` |
| Top level, candidate list, instances | `src/SoftwareRT_D3D12.cpp`, `include/Direct3D12.h` |
| Tracer and baked shading (shared with a Direct3D 11 build) | `shaders/include/SWKernel.hlsl` |
| Probe ray shading, hardware and software | `shaders/ddgi/ProbeTraceRGS.hlsl`, `shaders/include/Lighting.hlsl` |
| Direct3D 11 reference trace shader | `shaders/dx11/ProbeTraceCS_DX11.hlsl` |
| Probe schedule, teleport handling | `src/graphics/DDGI_D3D12.cpp` |
| SDK changes (Direct3D 11.0 rules mode, scroll snap, reset-only, active weight, fetch hooks) | `rtxgi-sdk/shaders/ddgi/`, `rtxgi-sdk/src/ddgi/` |
| Settings | `src/Configs.cpp`, `include/Configs.h` |

Paths are under `samples/test-harness/` unless they start with `rtxgi-sdk/`.
