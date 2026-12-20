# Software GI in the Test Harness: GPU BVH, prioritised probe updates, DDGI fixes

This note records what was built and measured for a DDGI that runs without hardware ray tracing on large, fully
dynamic scenes with emissive lights. It covers:

- the GPU cluster-LOD BVH and what it took from Mesa's RADV driver;
- what PhysX (and a Godot module that uses it) offers for BVH management;
- the Assassin's Creed style prioritised probe updates;
- the fixes made to DDGI itself.

**Superseded in part.** Section 1 describes the first cluster LOD design, which built a BVH over the cut on the GPU
every frame. The current design builds cells on worker threads and is described, with its measurements, in
[GameIntegration.md](GameIntegration.md). Sections 2 to 4 still hold.

All numbers are from Sponza with 5 camera-centred cascades (16x8x16 probes, 256 rays, `config/sponza-cascades.ini`)
on an Apple M-series GPU through Game Porting Toolkit. Each frame time is the harness's 1000-frame average.

## Measurement

**Quality**
- The reference is the harness path tracer (`app.renderMode=0`) at the same view.
- Errors are mean absolute differences in 8-bit units over the left 60% of the image (the UI excluded), averaged over
  3 screenshots.
- "blurred" downsamples both images 8x first, which removes the path tracer's own noise.
- "bias" is the mean signed difference: negative means darker than the path tracer.

**Timing**
- Compare frame times only between runs with the same screenshot schedule. Screenshot frames count in the 1000-frame
  average.
- Run-to-run spread is about ±1 ms.

## 1. GPU cluster LOD BVH (`app.softwareClusters`)

### What Mesa RADV does

The reference is Mesa `src/amd/vulkan/bvh` (MIT), read for ideas; no code was copied. RADV builds acceleration
structures on the GPU in these stages:

1. Leaf AABBs
2. Morton codes
3. Radix sort
4. LBVH (Karras), PLOC or H-PLOC
5. Encode to the hardware node format (8-wide on gfx12)
6. Bottom-up refit

It uses LBVH for small or updatable BLASes and PLOC for TLASes. RADV has no cluster acceleration structure extension:
cluster LOD is an engine-side idea (Nanite, meshoptimizer `clusterlod`).

### What was built

**Offline, at load (`src/ClusterBVH_D3D12.cpp`)**
- meshoptimizer `clusterlod` builds a cluster DAG per mesh, with all primitives merged (`app.clusterMergePrimitives`,
  Nanite-like).
- Each cluster has a small CWBVH8 BLAS and a 96-byte record: bounds, error, parent error and the first triangle's
  geometry.

**Per frame on the GPU (`shaders/ClusterBuildRGS.hlsl`, 9 kernels)**
1. Clear.
2. Select a DAG cut by projected error (`app.clusterError`). A cluster is kept when its own error is small enough and
   its parent's is not, and this is checked per instance.
3. Morton codes for the kept clusters.
4. Bitonic sort.
5. Karras LBVH.
6. Atomic bottom-up refit.
7. Pack into a 64-byte, two-child node layout.

All GPU loops are bounded, because an unbounded refit or LBVH loop hung the GPU once.

**Traversal (`SWTraceRay` in `shaders/SoftwareRayGen.hlsl`)**
- Walks the per-frame top level and enters each cluster's BLAS, with alpha tests on its triangles.
- Every instance (the scene tiled with `scene.tile`, the moving cube) goes through the same cut, so open worlds need no
  setup.

### Measurements

**Single Sponza (DXR 18.7 ms)**

| Probe rays | ms | vs DXR | Notes |
|---|---|---|---|
| Simplified proxy (CPU TinyBVH CWBVH8, vertex albedo) | 18.5 | 0.36 | |
| Cluster LOD, per-primitive DAG | 22.0 | 0.35 | cut 595 clusters |
| Cluster LOD, merged DAG | 23.4 | 0.33 | cut 928 |
| Cluster build only (not traced) | 18.6 | | build about 0.05–0.1 ms |

**Open world (`scene.tile=4`: 16 Sponza instances, 75k instance-cluster pairs; DXR 23.9 ms)**

| Probe rays | ms | Cut |
|---|---|---|
| Proxy | 29.5 | |
| Clusters, per primitive | 32.7 | 2540 |
| Clusters, merged, error 0.005 | 35.9 | 2604 |
| Clusters, merged, error 0.02 | 34.5 | 1526 |
| Clusters, merged, error 0.05 | 34.0 | 1321 |

- Building at 131k capacity costs about 0.4 ms.
- Probe tracing on the cut costs about 4–5 ms in both worlds: it does not grow with the world.
- Every software mode pays about +11 ms on the 4x4 world against +5.2 ms for DXR. That comes from shared passes
  (raster G-buffer draws, G-buffer shadow rays through full BLASes), not from probe tracing.

**Where the two levels cost about 2.7 ms over one SAH BVH (single Sponza)**

| Variation | ms |
|---|---|
| Top level only, every ray missing | 13.2 |
| Whole scene through the same BLAS walker | 19.3 |
| Packed child boxes, eager leaves | 22.6 |
| Near-first with 3 call sites | 22.8 |
| Top stack of 8 | 22.1 |
| Constant hit shader | 22.1 |
| No alpha test | 21.8 |
| 64-triangle clusters | 22.2 |
| 256-triangle clusters | 22.3 |

Layout, stack, shading, alpha and cluster size don't explain it. The cost is overlapping cluster boxes and re-entering
many small BVHs.

**One BVH over the cut (`app.clusterSingleBVH`, the default)**
- The CPU keeps each cluster's triangles. A worker thread selects the cut (the same test as `ClusterSelect`), puts the
  static instances' cut triangles in world space and builds one CWBVH8 (`BuildHQ`). It reruns only when the camera
  has moved 0.25 m or the error changed, rebuilds only if the cut changed, and swaps between two BVH sets as the proxy
  does. Moving instances stay in their own BVHs.
- Rays walk it with the plain CWBVH8 walker, so there is no top level and no per-cluster re-entry. Hits are shaded by
  `SWClusterCHS`, with the voxel lighting cache as the full TinyBVH path uses it.
- Sponza at error 3: 427 clusters, 46k triangles, built in about 53 ms on the worker.

Cost of one probe trace (5 cascades, all traced every frame; frame time with the trace repeated 5 times minus once,
over 4; GPTK reports no GPU timestamps):

| Probe rays | ms |
|---|---|
| DXR | 2.2 |
| Cluster LOD, single BVH, voxel cache | 2.6 |
| Full TinyBVH, voxel cache | 3.0 |
| Cluster LOD, single BVH, shadow rays | 3.3 |
| Proxy | 3.6 |
| Cluster LOD, per-frame GPU top level | 6.8 |

**What didn't help**
- G-buffer shadow rays on the cut: slower (26.1 / 38.0 ms) and worse (0.45 vs DXR). Reverted.

**Next steps, not done**
- A wider top level, or PLOC / H-PLOC as RADV uses for TLASes, to cut the overlap.
- A lazily rebuilt per-instance BLAS over the cut, so far copies get one BVH rather than many cluster re-entries.

## 2. PhysX for BVH management

The reference is NVIDIA-Omniverse/PhysX (Apache-2.0), commit f87feb8.

**What PhysX does**
- `AABBPruner` keeps a static tree and a dynamic tree.
- A stale tree is rebuilt incrementally over N frames on a copy (`setRebuildRateHint`, `buildStep`). Meanwhile moved
  objects are refit, and objects added during the rebuild go to a companion bucket pruner until the swap.
- `IncrementalAABBTree` supports insert, update, remove and rotations.

**The Godot module** (uno1982/godot `feature/physx5-module`, `PXTGI3D`)
- It traces collision shapes as GI proxies.
- It does not use PhysX's BVH. Its own CPU tree over shape bounds refits moved bodies each frame, fully rebuilds after
  15 frames of motion, and rescans at most every 10 frames.

**Conclusion**
- No PhysX dependency is needed. The per-frame GPU cluster top level costs 0.05–0.4 ms to rebuild from scratch, so
  there is nothing to refit.
- PhysX is useful in an engine only as the source of "what moved". Its refit-plus-amortised-rebuild pattern fits the
  CPU instance level, if one is ever kept.

## 3. Assassin's Creed style prioritised probe updates (`ddgi.ac.*`, UI "Prioritised Probe Updates (AC)")

AC Valhalla's probe selection gives a budget of probes a frame (512 or 1024) by priority:

1. New probes from the volume moving: a full update (AC: quarter resolution), 0–50% of the budget.
2. A G-buffer update (re-trace) at full resolution, round robin per cascade from the biggest, about 16% of what is
   left.
3. A lighting-only update with the rest, round robin the same way.

### Implementation

**SDK changes**
- `DDGIVolumeResourceIndices` grows to 64 bytes with `probeScheduleUAVIndex` and `rayHitCacheUAVIndex`
  (`0xFFFFFFFF` means off).
- `GetDDGIVolumeNumTex2DArrayDescriptors()` is 9: 3 descriptors per volume for the application.
- Blending, relocation and classification read a per-probe schedule texel holding the mode, rotation generation,
  frames since the last update and a history override:
  - A skipped probe keeps its texels.
  - An updated probe blends with its own ray rotation (`DDGIGetScheduledRayRotation`).
  - Its hysteresis is `h^frames`, so its time response stays as before.

**Harness changes (`ScheduleProbes` in `src/graphics/DDGI_D3D12.cpp`)**
- A CPU scheduler runs every volume every frame and fills the schedule texture through an upload ring.
- New probes:
  - scrolled-in probes are found by their grid place (which survives the SDK folding its offsets back to 0), plus
    never-traced ones;
  - each is traced `ddgi.ac.newTraces` times (default 4), with the traces averaged evenly so relocation can settle.
- Then the trace share and the relight share, each with its own global cursor over all probes, biggest cascade first.

**Trace shader (`ProbeTraceRGS.hlsl`)**
- A traced ray stores its hit in a 2-texture hit cache: world position and distance; albedo, emissive and normal.
- A lighting-only update relights the cached hit with fresh shadow rays and the volumes' irradiance. It keeps the fixed
  rays' distances.
- A ray an inactive probe didn't trace is marked "not cached", so a relight traces it.

**Deviation from AC:** new probes get full rays rather than a quarter, because the SDK blend expects every ray.

### Measurements

Static Sponza, DXR (screenshots at frames 600/750/900):

| | ms | Blurred error vs PT | Bias |
|---|---|---|---|
| Every probe every frame | 18.7 | 4.49 | −1.87 |
| AC, 512 probes (82 traced, 430 relit) | 14.5 | 4.30 | +0.02 |

With AC's budget raised to every probe, all traced, the result matches the default (0.19 apart) at the same 18.8 ms. So
the scheduler adds nothing beyond its choice of probes.

Software probe rays, static:

| | Default | AC |
|---|---|---|
| Proxy | 18.7 ms | 13.9 ms |
| Cluster BVH | 23.7 ms | 14.9 ms |

AC is also closer to the path tracer's brightness in both modes (bias about −0.1 vs −1.7).

**Under motion** (`RTXGI_ANCHOR_SWAY=<frames>` moves the cascades ±6 m with the view still; "vs static" is the error
against the still image):

| | Default | AC |
|---|---|---|
| Sway over 200 frames | 0.53 | 1.18 |
| Sway over 12 frames (3 m a frame) | 0.64 | 2.67 |

With relighting off (trace share 1) the slow sway gives 0.90. (Measured with new probes capped at half the budget; they are
now all updated each frame, over the budget if need be, so motion no longer outruns them.) Lights that move (the emissive cube) update visibly in both modes.

**Bugs found on the way**
- A scrolled-in probe kept the relocation offset of the probe that left: fixed in the SDK (section 4).
- An inactive probe's untraced rays left stale hit-cache entries that a later relight shaded as hits at the world
  origin, showing as dark blotches on sun-lit walls: now marked "not cached".

## 4. DDGI fixes

### Unbiased probe blending (`ddgi.volume.N.unbiasedBlend`, on in `sponza-cascades.ini`)

The original blend is biased to dark in three ways:
- It lerps the history in gamma-encoded space. Since E[x^(1/γ)]^γ < E[x] (Jensen), a long history of noisy samples
  settles low.
- It drops the hysteresis by 0.75 only when a sample is darker than the history.
- It enforces a smallest step (1/1024) only when darkening. Its brightness clamp also limits only brightening.

The option blends in linear space and applies those rules either way.

| | Blurred error vs PT | Bias | Frame-to-frame change | ms (frame 2000) |
|---|---|---|---|---|
| Original | 4.49 | −1.87 | 2.35 | 16.1 |
| Unbiased | 4.21 | −0.43 | 2.29 | 16.1 |

Linear blending alone only moved the bias from −1.87 to −1.68: the one-sided rules were most of it.

### Scrolling at most one plane per axis per frame (`DDGIVolumeBase::ComputeScrolling`)

The SDK could scroll several cells in one frame, but blending clears only one plane per axis. A fast move or a teleport
left the other planes holding the far side's stale irradiance. The volume now catches up over the following frames.

### Resetting scrolled-in probes (`ProbeRelocationCS`, `ProbeClassificationCS`)

A probe that scrolls in kept the relocation offset and state of the probe that left. Both are now reset (offset 0,
active) in the frame blending clears the probe. The default mode re-converged within frames anyway. With per-probe
scheduling, the stale offset sat for hundreds of frames, sometimes inside walls: the 200-frame sway error dropped from
7.8 to 4.9 against the path tracer.
