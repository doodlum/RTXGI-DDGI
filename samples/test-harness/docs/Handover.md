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

**The goal is not met.** The reviewers have not agreed (see "Reviews" below), the timing tables are stale,
and nothing has been compiled by FXC or run on a Direct3D 11 device.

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
