# Software ray traced DDGI for large dynamic game worlds

Design for integrating the test harness's software ray tracing path into a Direct3D 11 open world game
(Skyrim SE, Fallout 4). It states what is built and measured in this repository, what a game integration must
add, and what is not solved.

Every claim carries one of three marks:

- **[built]**: in the harness and exercised by a test named in section 9.
- **[measured]**: a number in section 9, from a log. Section 9 says of which build: most tables predate
  the latest shading changes.
- **[integration]**: design only. Not in the harness.

`docs/SoftwareGI.md` describes earlier experiments (voxel caches, proxies, the probe schedule's first version). Where
the two disagree, this document is current.

## 1. Goal and constraints

Diffuse global illumination from DDGI probe cascades around the camera, with the probe rays traced in a
compute shader instead of DXR.

- **Direct3D 11.0 rules on the required path.** That means, for every shader in the pipeline:
  - Shader Model 5.0: resources at fixed registers, no register spaces, no resource arrays indexed at run
    time (a texture array declared at consecutive registers may be indexed by a literal only), no
    `ConstantBuffer<>`, no wave intrinsics;
  - no load from a typed UAV of a multi-channel format (D3D11.0 allows typed UAV loads of single-channel
    32-bit formats only);
  - no write to part of a texel of a UAV (it compiles to such a load);
  - no thread sync inside varying flow control (an FXC rule);
  - no texture bound as SRV and UAV in the same dispatch.
- **Consequence: a ray hit cannot sample the hit material's textures**, because a D3D11 shader cannot index
  an arbitrary texture. Everything a hit needs is baked into buffers.
- **Direct3D 12 paths are optional.** Section 11 lists them. None is needed for correctness.
- **The world is always moving.** The camera moves every frame, cells stream in and out, doors and clutter
  move and come to rest. Nothing may depend on the scene standing still.
- **Scale.** Skyrim loads a 5 x 5 grid of 58.5 m exterior cells (about 290 m across) with thousands of placed
  references per cell, plus distant LOD beyond.
- **Out of scope:** skinned actors and wind-animated trees as ray traced geometry. They receive GI from the
  probes but do not occlude or bounce light. Specular reflections are out of scope.
- **Allowed:** discrete LOD switches (pop-in) in the traced scene, and rebuilds that land some frames late,
  as long as the cost per frame is bounded.

## 2. Overview

```
once per mesh (worker thread; cached on disk in a game)
  mesh ──> cluster LOD DAG (meshoptimizer clusterlod)
       ──> per cluster triangle: baked albedo, alpha coverage, emissive, normals   (32 bytes)
       ──> for meshes that can move: up to 12 BLASes over uniform cuts of the DAG, CWBVH8

continuously (worker threads)
  objects at rest ──> cells: one CWBVH8 per large object (object space) or per 64 m grid cell of small
                      objects (world space), over the DAG cut for the camera; only changed cells rebuild

every frame (frame thread)
  objects that move ──> pick one prebuilt BLAS by distance
  top level: one binary BVH over cells + moving instances, and one "live word" per object; rewritten

every frame (GPU)
  probe schedule: which probes are traced, which are relit from cached hits, which are skipped
  probe rays ──> top level ──> cell BVH or instance BLAS
             ──> hit shaded from baked attributes + direct light + the cascades' irradiance
             ──> a ray that ends without a hit takes the coarser cascades' light at its end
  DDGI probe blend, relocation, classification (RTXGI's, restructured to the D3D11.0 rules: section 7)
```

## 3. Mesh preprocessing

Done once per unique mesh. **[built]** for the build itself, which the harness runs at load;
**[integration]** for the disk cache, for running it during streaming, and for its budget.

1. **Cluster LOD DAG.** meshoptimizer's `clusterlod` partitions the mesh into clusters of up to 128
   triangles, then repeatedly groups, simplifies and re-clusters them. Each cluster records the error of its
   own simplification and of its parent group, so any cut through the DAG chosen by an error threshold is
   watertight. Vertices are only removed, never moved, so every level indexes the mesh's original vertices.
2. **Baked triangle attributes** (section 6): 32 bytes per cluster triangle, for all DAG levels.
3. **Moving-instance BLASes.** Up to 12 CWBVH8 trees over uniform cuts of the DAG (error thresholds
   spaced geometrically from the finest level to the coarsest). Built only for a mesh that has at least one
   object flagged *may move* (section 4.2): for every such mesh of up to `clusterInstanceMaxClusters`
   clusters (default 256, about 16,000 triangles), and for a larger one if the scene description gives it a
   motion. A mesh with no such object (Sponza's own building in the harness) gets none and can only ever be
   traced through cells.

The DAG holds about twice the mesh's triangle count across its levels **[measured]**. Sponza (262,267
triangles) takes 310 to 380 ms to build on one thread **[measured]**. That figure is the DAG alone: the
bake pass and the BLAS builds (12 SAH builds over up to the DAG's triangle count in total) were not timed
separately.

**[integration]**
- The cache key is a hash of the mesh's vertex and index data plus the build settings.
- A mesh without a cache entry is not traced until its build finishes (it pops in). The first visit to an
  area with no cache is therefore a burst of builds at roughly 1.2 to 1.5 ms per 1,000 triangles of one
  worker core for the DAG, by the Sponza figure, plus the BLAS builds for meshes that may move (not
  timed). The integration must queue these by distance and bound the workers; a prebuild step over the
  game's meshes avoids the burst. Not built, not measured.
- Mesh data is allocated per mesh and freed when no present object uses it (section 4.8).

## 4. Scene structure

### 4.1 What a traced object is

A traced object is **one triangle mesh with one world transform**. **[built]** In the harness that is a
`MeshInstance`.

**[integration]** A game reference is not that. The mapping:

| Game content | Traced as |
| --- | --- |
| A static with one or more shapes (`BSTriShape`) | One object per shape, each with the shape's world transform |
| A door, lever or trap animated by its node hierarchy | One object per shape; the shape's *world* transform is read each frame after animation, so a swinging door leaf is a moving object and its frame is an object at rest |
| Havok clutter | One object per shape; moving while the body is awake |
| Terrain (`BSLand` quadrants) | One object per quadrant, baked like any mesh; its vertex colours and layer blend are evaluated by the bake pass (section 6) |
| Object and terrain LOD (`BSMultiBound` LOD blocks) | One object per block, at rest |
| Skinned or wind-animated geometry | Not traced |

The integration needs a stable 32-bit id per traced object (shape pointer plus generation is enough) and a
hook where world transforms are final for the frame.

### 4.2 The state of an object

The game reports four things per traced object. In the harness these are `MeshInstance::dynamic`,
`present`, `moving` and `version` (`Scenes.h`), driven by a scripted animation and a distance-based
streamer. **[built]**

| State | Meaning | Who sets it in a game **[integration]** |
| --- | --- | --- |
| `dynamic` (may move) | Declared once: this object can ever be traced as a moving instance. Its mesh gets BLASes (section 3) | From the form type: doors, activators, Havok clutter, anything with a controller. Architecture and terrain are not |
| `present` | Loaded and enabled | Cell attach and detach, enable and disable |
| `moving` | Its transform changed within the last 20 frames | The transform update hook |
| `version` | Counts its changes of transform or state while not moving | Same |

An object that is present and not moving is *at rest*. A global epoch counter is bumped whenever any object
changes state. On a frame in which it has not changed and no snapshot was applied, the frame thread looks
only at the objects on its candidate list (section 4.6), not at every object.

An object that is not flagged `dynamic` and moves anyway is the exception of section 4.5.

### 4.3 Objects at rest: cells

Objects at rest are merged into prebuilt BVHs called cells, so a ray walks one tree per region instead of
one tree per object.

- **Cut selection.** For each object at rest, keep the DAG clusters whose own error, projected at the
  camera distance, is under the threshold and whose parent's is not (`clusterError`, default 4: error over
  distance in units of 0.1%). An object whose bounding radius is under `instanceCullSize` (default 0.004)
  times its distance is left out entirely unless it is emissive.
- **Own cells.** An object at least `clusterOwnSize` (default 8 m) across gets a BVH of its own, built in
  its **object space**. Its top-level record carries the world-to-object transform. Rotating such an object
  does not degrade its BVH, and moving it once (a version change) rebuilds only that BVH.
- **Grid cells.** Smaller objects go whole into the cell of a uniform world grid (`clusterCellSize`,
  default 64 m) that contains their centre, merged in **world space**.
- **Change detection.** Per cell, three hashes: the cut (which clusters), the versions of the members that
  cannot be traced as instances, and the versions of the members that can. A cell whose three hashes match
  its live build is not rebuilt.
- **Rebuild.** TinyBVH's SAH builder with spatial splits, converted to CWBVH8, in parallel on up to 6 worker
  threads. One snapshot (a pass over all cells) is in flight at a time. A snapshot starts when the camera
  has moved 0.25 m or the set of objects at rest has changed (at most every 4th frame for the latter).
- **Publish.** When the workers finish, the frame thread copies the rebuilt cells into a GPU arena (two
  buffers, first-fit free list) and switches the top level to them in the same frame. Arena ranges freed by
  a snapshot are reused only after the next one, so the GPU never reads a range being overwritten.
- **No room.** A cell that does not fit the arena or the cell table is not published; its previous build
  stays live, the failure is logged and counted, and the build is retried at the next snapshot. This is a
  cliff, not a degradation: section 9.12 has a test in which one grid cell never fits, every snapshot
  rebuilds and discards it (1.4 to 1.6 s of worker time each), and its members stay instances. There is no
  fallback to a coarser cut for a cell that does not fit. **[built]** as described; the fallback is not
  built.
- The frame thread waits for a snapshot in two cases only: the first one after load, and after a teleport
  (section 4.7). **[built]**

### 4.4 Cells are a cache: live words

A cell build can be stale the moment it is published: a member may have started to move, been streamed
out, or come to rest somewhere else. Rather than rebuild at once, the cell is treated as a cache and each
object carries a **live word**, rewritten every frame in the top-level buffer: the id of the cell build
that holds the object *as it is now* (same version, present, not moving), or 0. **[built]**

- A cell triangle carries its object's index. The tracer accepts the hit only if the object's live word
  equals the id of the cell build being traversed. So an object that wakes, leaves, or moves is removed from
  every ray's scene **in the frame it happens**, with no rebuild.
- A cell is flagged for this check only while it holds a stale member. The flag is computed from the
  cell's own member list (each member's live word compared with the cell's build id), so it does not
  depend on which cell the object would belong to now. It is recomputed on the frames in which an object
  changed state or a snapshot was applied, not on the others. Cells in which nothing changed skip the
  check.
- **Culled objects.** An object the snapshot left out for its size (section 4.3) gets a reserved live
  word, "culled as of version v", when the snapshot is applied. The frame thread then skips it with one
  comparison until its version changes or a later snapshot (a nearer camera) takes the mark back. Without
  this, the frame thread tested every culled object against the camera every frame: 8 ms at 200,000
  objects (section 9.12).
- An object at rest that no live cell build holds, and that can be traced as an instance, is traced as an
  instance until a cell build picks it up. So an object that comes to rest stays in the rays' scene
  throughout.
- Because stale cells stay correct, their rebuild is **lazy**: a cell is rebuilt for a level-of-detail
  change, or for members that came to rest or left, no sooner than `clusterRebuildCooldown` frames (default
  30) after its last build. This bounds the CPU and upload cost of a busy cell.

### 4.5 Objects that move: instances

A moving object whose mesh has moving-instance BLASes is a top-level record: its world-to-object transform
and the root of one of its mesh's prebuilt BLASes, picked each frame by the same error-over-distance rule.
Nothing is rebuilt when it moves. A moving object under the size cull is left out of the top level.
**[built]**

The cull and the BLAS pick use the camera position of the last snapshot **launched** (the same point the
cells' cut was taken for, so cells and instances cull alike). With the camera moving, that point is up to
0.25 m plus one snapshot's travel behind the camera.

**The exception.** A moving object that cannot be an instance (it is not flagged `dynamic`, or its mesh
is over `clusterInstanceMaxClusters` and the scene description gave it no motion) keeps being traced where its
cell last built it, until it comes to rest and its cell is rebuilt at the next snapshot. For as long as it
moves, the rays see it at its old place. **[built]**, as the lesser evil to dropping it from the scene.
No test in section 9 exercises this case. **[integration]** Build the mesh's BLASes on a worker the first
time such an object moves and flag it `dynamic` from then on; until they are ready the stale placement
stands. Not built.

### 4.6 Top level

One buffer, rewritten every frame by the frame thread: **[built]**

- a header;
- a binary BVH (median split, one item per leaf) over the cells and the moving instances together, so a ray
  meets both front to back;
- one record per item: three world-to-BVH-space rows and four words (cell build id or full-detail BLAS
  root, object index, flags, BVH root);
- the live words, one per object (copied from a cached array).

**What the frame thread looks at.** A *candidate list* holds the objects that may need a top-level record
this frame: those that can be instances, that no live cell build holds as they are, and that the last
snapshot did not cull for size. The list and the cached live words are recomputed, with a pass over every
object, only on a frame in which an object changed state or a snapshot was applied. On every other frame
the cost is per candidate, not per object.

Cost on the frame thread **[measured]** (sections 9.10, 9.12): 0.16 ms with one moving instance
and 20,000 objects; 0.38 to 0.55 ms with 410 to 940 instances; 5.4 ms with 17,600 instances (20,000
objects all moving at once); 0.6 to 1.3 ms at 200,000 objects with the camera walking and 26 to 2,400
instances. With many candidates it is still a full rebuild of the binary BVH every frame, about 0.3 µs per
instance, single threaded: fine for hundreds to a few thousand moving objects, not for tens of thousands.
With the camera moving a snapshot is applied on roughly every other frame, so the pass over every object
runs that often; it is included in the 200,000-object figure.

Tried and removed: splitting each cell's top-level entry into up to 16 tighter boxes (re-braiding). It was
slower on every scene at the time (Sponza 3.41 to 4.37 ms per full update; 100 Sponzas 7.7 to 9.7); the
logs of that experiment were not kept.

### 4.7 Streaming and teleports

**[built]** in the harness as a distance test around the camera with 5% hysteresis (`scene.streamRadius`),
exercised with the camera sweeping through 100 copies of Sponza.

- An object streamed **out** has its live word cleared the same frame; its cell is rebuilt or freed lazily.
- An object streamed **in** that cannot be traced as an instance (the usual case for architecture) is not
  traced until the snapshot that builds its cell is published. It pops in.
- **Teleport and "world changed".** When the camera moves more than `clusterJumpDistance` (default 16 m)
  in one frame, or the application says the world changed without the camera moving far (a load door
  between two interiors at the same coordinates: `swWorldChanged` in the harness, one flag), then in that
  frame: **[built]**
  - the snapshot in flight is applied, and a new one for the new position is built and **waited for**;
  - every probe of every volume is cleared, so that no probe keeps light from the place left;
  - the cascades jump to the new position in one step. (RTXGI scrolls a volume one probe plane per axis
    per frame; without `SetProbeScrollSnap`, added to this repository's SDK, the finest cascade arrived
    over up to 45 frames and its probes were counted as new twice.)
  - probe relocation and classification are reset, and the prioritised schedule (section 7.1) restarts:
    every probe is new again.
  The wait was 45 to 60 ms in the test **[measured]**. The four frames after it trace every probe
  (section 9.11); that cost is the full update of section 9.3 and is the visible price of a teleport. In a
  game a load door or fast travel has a loading screen that hides both.
- **[integration]** The grid should be aligned to the game's cells (58.5 m in Skyrim) so attaching a game
  cell dirties one grid cell rather than four.
- **[integration]** Interiors. A ray of the coarsest cascade that misses returns the sky's radiance (the
  finer cascades' rays take the coarser cascades' light instead: section 5). In an interior cell the sky
  radiance must be zero (or the cell's ambient), set per frame from the cell type. The harness has one
  constant sky colour. Not built.

### 4.8 Capacity and memory

**[built]** Fixed limits in the harness:

| Limit | Value | When exceeded |
| --- | --- | --- |
| Top-level items (cells + instances) | 65,536 | Extra instances are left out; counted and logged (tested: section 9.12) |
| Cells | 32,768 | The build is not published and is retried (section 4.3) |
| Live words (objects) | 262,144 | An object with a higher index is never put in a cell |
| Top-level stack | 32 entries | A deeper push is dropped: geometry behind it is missed, silently |
| Cell and BLAS stack | 48 entries | The same |
| Arena | Two buffers of fixed size (nodes; triangles, `app.clusterArenaTris`, default 1,000,000), first-fit | The build is not published and is retried (tested: section 9.12) |

The stacks hold whole node groups (two words each), so node indices are full 32-bit.

**[integration]** The harness loads every mesh at start into one attribute buffer and one BLAS arena and
never frees them. A game must instead:

- allocate each mesh's baked attributes (32 bytes per cluster triangle, about 64 bytes per source triangle)
  and BLASes from a free list when the mesh is first needed, and free them when no present object uses the
  mesh, with a delay so that walking back and forth does not thrash;
- keep the cluster DAG (CPU side, for cut selection) under the same lifetime;
- size the buffers for the worst loaded set. The kernel reads each kind of data from **one** buffer at a
  fixed register. D3D11 guarantees a resource of 128 MB and allows up to a quarter of dedicated video memory
  (capped at 2 GB) where the driver agrees. What 128 MB holds:
  - **Baked attributes** (32 bytes per cluster triangle, about 64 per source triangle): 2.0 million source
    triangles of unique loaded meshes. (The harness keeps the bake's inputs, about 28 bytes per cluster
    triangle, after the records in the same buffer; a game would bake from a temporary buffer.)
  - **The triangle buffer** is the tighter one. It holds, at 48 bytes a triangle, the cells' cuts *and*
    every moving-instance BLAS of every loaded mesh that may move. A mesh's 12 BLASes together hold up to
    about the DAG's triangle count, so about 96 bytes per source triangle: 128 MB is 1.4 million source
    triangles of may-move meshes with nothing left for cells. A game must build fewer BLAS levels, or only
    for meshes actually seen moving, or split the buffer.
  - Splitting a kind of data over several buffers would need a second register and a select per fetch.
  Not built, not measured.
- budget the probe textures too (section 9.9): at the test's sizes, ray data and the two hit caches are
  126 MB for five cascades.

Arena fragmentation over hours of play is untested.

## 5. Tracing

One compute dispatch per probe volume, one thread per ray. **[built]**

- The whole tracer and the baked shading are one include file, `shaders/include/SWKernel.hlsl`. It declares
  no resources: the includer supplies five accessors (top level, arena nodes, arena triangles, baked
  attributes, blue noise).
- Top level: stack of 32, nearer child first. Cells and BLASes: CWBVH8 (compressed 8-wide, 80 bytes per
  node), after TinyBVH's and Capsaicin's traversal kernels, stack of 48 node groups.
- Every record transforms the ray into its BVH's space (identity for grid cells).
- Triangles are stored unindexed with the BVH (three float4), carrying the object index, flags, and the
  cluster triangle index used to fetch baked attributes.
- Shadow rays for direct light at probe hits use the same structure with early exit.
- **Ray length.** A cascade's rays are as long as the cascade is wide (32 m for the finest at the test's
  sizes, 512 m for the coarsest), times `ddgi.cascades.rayLength` (default 1) for all but the coarsest.
- **Past a ray's end** (the far field). A ray of a finer cascade that ends without a hit does not return
  the sky. It takes, at its end point, the irradiance of the coarser cascades for a surface facing along
  the ray, divided by π, each cascade weighted as in the screen pass; the sky fills only what no coarser
  cascade covers. Before this, a ray down a hall longer than its cascade returned sky. It is an
  approximation: a cosine-weighted average of what lies beyond, not what the ray would have hit. The
  coarsest cascade's rays end in the sky. **[built]**, in the shader both the hardware and software paths
  use.
  - A coarser cascade counts only as far as the probes around the ray's end are active
    (`DDGIGetVolumeActiveWeight`, added to the SDK's `Irradiance.hlsl`): where they are all inactive (open
    air with nothing within a probe spacing) the cascade has no light to give, and the next coarser one,
    and in the end the sky, is asked. Without this, rays into open sky returned black.
  - A fixed ray (relocation and classification; never blended) skips the lookup.
  - Cost and status: section 9.14. The leak check for it has not been run.
- **Bounce light at a hit** is read from all cascades, finest first, as the screen pass reads them. Before
  this it was read from the tracing cascade alone, so a hit outside that cascade's box got none.
  **[built]**

**D3D11 bindings.** With `app.dx11Compatible=1` (the default) the harness's probe tracing shader reads the
five kernel inputs through fixed registers and never indexes a resource array for tracing or hit shading.
The harness itself is a Direct3D 12 program and its shader is compiled as Shader Model 6.6 (the fixed
registers sit in a register space, which is a 5.1 feature); what it shares with a D3D11 build is the kernel
source. `shaders/dx11/ProbeTraceCS_DX11.hlsl` is a standalone reference shader for a game: the same kernel
with every resource at a fixed register without spaces, the RTXGI SDK's irradiance functions, and no
dependence on the harness. Verification status is in section 9.11.

## 6. Shading without textures

Each cluster triangle has 32 bytes, baked once per mesh on the GPU by a compute pass that binds the mesh's
textures the ordinary way: **[built]**

| Bytes | Content |
| --- | --- |
| 0–11 | Three corners: albedo (8 bits a channel, square root encoded) and alpha coverage (8 bits) |
| 12–23 | Three corners' emissive: 9 bits a channel, shared 5 bit exponent |
| 24–31 | Three corner normals, object space, octahedral 2 x 8 bits (the mesh's vertex normals) |

The values are **per shared vertex**, like vertex colours: every corner at the same position of the same
material primitive at the same DAG level holds the same value, so a hit's albedo,
coverage, emissive and normal blend across triangle edges without a step. Before this change each
corner held an average over its own triangle only, and every triangle showed as a flat patch.

A vertex's value is the texture projected onto its hat function: over every triangle around it, the
integral of the barycentric that is 1 at the vertex times the texture, over the integral of that
barycentric, by area. Each triangle is sampled on a grid as dense as the texture's texels over it (4 x 4 to
32 x 32), the colour read at the mip whose texels match the grid spacing, so every texel counts. Albedo
averages only the samples that pass the material's alpha test; coverage is the share that passes, the
alpha read at mip 0. A vertex of a coarse DAG level therefore carries the average of the texture area its
triangles span. One GPU thread per shared vertex; the CPU supplies each triangle's area and each vertex's
list of corners. Colours do not cross materials or DAG levels (the key includes both). A vertex the mesh
splits at a UV seam is still one point (the key is its position), so the seam shows no step; the normals
stay the mesh's own, hard edges included.

**Limit.** A vertex colour cannot hold detail finer than its triangles: a thin trim (the gold band on
Sponza's curtains) spreads into a gradient as wide as the triangles at its edge. The probes see a
surface's colour averaged over the area a ray footprint covers, so this matters less to GI than it shows
in the albedo debug view.

A hit is shaded as in the RTXGI sample: albedo and normal, direct light, the previous frame's probe
irradiance for further bounces, and emissive.

**Lights.** The directional light gets a shadow ray per hit. All spot and point lights together get **one**
shadow ray per hit: each light's unshadowed contribution at the hit is computed (no ray), one light is
picked with probability proportional to it, the shadow ray goes to that light, and its contribution is
scaled by the total over its own. The pick uses a random number per ray and frame, so a probe's 256 rays
and the blend over frames average the lights. The cost per hit is one shadow ray plus a loop over the
lights with no ray in it. **[built]**, in both trace shaders; section 9.13 has the image and the timing.
The loop is over every light in the scene: with hundreds of lights the integration must give each hit a
short list (the nearest few from a grid). Not built.

The harness's own screen-space direct lighting still traces a shadow ray per light per pixel; that is the
harness, not the probes, and a game has its own direct lighting.

**Alpha tested geometry** (foliage, fences). Three D3D11 modes and one D3D12 mode exist (`clusterAlpha`);
section 9.6 compares them. The default treats coverage as the probability that a ray is stopped, with a
blue noise threshold per ray that changes every frame, so across a probe's rays and frames foliage blocks
light in proportion to its opacity.

**[integration]** In the game, the bake pass runs per mesh with the game's own material bound. It needs
the diffuse texture, the glow texture and the alpha threshold; for terrain, the layer textures, blend
weights and vertex colours. Baked attributes go into the disk cache with the DAG. Texture swaps on a
reference (Skyrim texture sets) need a bake per (mesh, texture set) pair.

## 7. Probes

RTXGI DDGI volumes, five cascades centred on the camera, each double the spacing of the last. **[built]**

### 7.1 Prioritised updates

Each frame a budget of probes (default 512 of the 10,240) is updated, after Assassin's Creed Valhalla's
probe selection: **[built]**, on by default.

- New probes (scrolled in by camera movement, never traced, or made new by a teleport) are traced first,
  all of them, over the budget if need be, on each of their first `acNewTraces` frames (default 4), so
  that relocation and classification settle before the probe joins the round robin.
- Of the rest of the budget, 16% of the probes are **traced**: their rays are traced and each hit is stored
  in a hit cache (position and distance; albedo, emissive and normal).
- The rest are **relit**: their cached hits are shaded again with fresh shadow rays and the current probe
  irradiance, without tracing the probe ray.
- Probes not in the budget are skipped by blending, relocation and classification.

So with the defaults a frame traces about 82 probes' rays (21,000 probe rays) and relights 430 probes
(110,000 cached hits, each with a shadow ray). A change in lighting reaches all probes in 20 frames; a
change in geometry is seen by a probe when it is next traced, up to 125 frames later, unless the probe is
new. Nothing raises the priority of probes near an object that changed: not built.

After a teleport every probe is new: 40,960 probe traces over four frames, that is four full updates
(section 9.11).

### 7.2 The update passes under the D3D11.0 rules

RTXGI's probe blending, relocation and classification shaders are written for Direct3D 12 and Vulkan. As
shipped they break the rules of section 1: they load from the typed UAVs they write, write parts of
texels, return before a thread sync, and declare register spaces and `ConstantBuffer<>`.

This repository's copies have a mode, `RTXGI_DDGI_SM50`, that follows the rules: **[built]**

| SDK as shipped | Under `RTXGI_DDGI_SM50` |
| --- | --- |
| Blending reads the texel's history from the UAV it writes | From a read-only name, `OutputRead` |
| Blending's border texels copy interior texels from the UAV after a sync | From a `groupshared` array the interior threads fill |
| Blending returns early for unmapped or skipped probes, before the sync | A flag; every thread reaches the sync |
| Blending's ray cache (`BLEND_SHARED_MEMORY`) is filled and synced after the early returns | Every thread reaches its sync; a group whose probe is not blended loads nothing |
| Blending's scroll cache (`BLEND_SCROLL_SHARED_MEMORY`) syncs inside a conditional | Forced off (each thread tests the scroll itself) |
| Relocation and classification read and partly write the probe data UAV | Read from `ProbeDataRead`, write whole texels |
| The fixed-ray stores write one channel of a ray data texel | Whole texels (four-channel ray data format only) |
| `ConstantBuffer<>`, register spaces | With fixed registers (`RTXGI_DDGI_BINDLESS_RESOURCES=0`): a `cbuffer`, plain registers, SRVs for what a pass only reads |

- **The harness runs this mode by default**, for the update passes and (with `app.dx11Compatible=1`) for
  the trace's ray stores. On Direct3D 12 the read-only names are the UAVs themselves, so the harness
  executes the restructured logic but not the D3D11 bindings. `RTXGI_DDGI_SM50=0` in the environment runs
  the SDK's original update passes for comparison (section 9.8). The mode costs 0.12 ms a frame with every
  probe blended (Sponza, 16.57 to 16.69 ms) **[measured]**.
- **[integration]** On D3D11 the read-only names are SRVs of **copies**: before blending, copy the
  irradiance and distance textures (`CopyResource`; 0.5 MB and 2 MB per volume at the test's sizes); copy
  the probe data texture before **every** pass that writes it: relocation, classification, and each of
  their reset passes when one runs. Ray data is written by the trace as a UAV and read by the three passes
  as an SRV. No D3D11 backend for the SDK's C++ exists: resource creation, the copies and the dispatches
  are for the integration to write. Not built.
- The fixed-register declarations exist only when the shaders are compiled with
  `RTXGI_DDGI_SHADER_REFLECTION=1` (or with the SDK's resource management on); that is how the check
  scripts compile them.
- The probe schedule is declared `Texture2DArray<uint4>` in this mode (a UINT format), so that the bit
  patterns it carries survive the load.
- Probe variability (`ReductionCS.hlsl`) is not converted and not needed.

### 7.3 The reference trace shader and the schedule on D3D11

`ProbeTraceCS_DX11.hlsl` binds, all at fixed registers without spaces: the four kernel buffers and blue
noise (t0 to t4); instance transforms, lights and the cascades' constants (t5 to t7); the traced cascade's
probe data, schedule and hit caches (t8 to t11); and every cascade's irradiance, distance and probe data
as three texture arrays of `SW_NUM_VOLUMES` elements (from t12, t18 and t24), which the bounce light and
the far field of section 5 need. A cascade's textures are selected by an if-chain over literal indices,
hooked into the SDK's irradiance function through two macros added to `Irradiance.hlsl`, so one copy of
that function serves all cascades. Its lighting follows the harness's formulas; the differences left are
listed in its header. **[built]** as source and compile-checked (section 9.15); never executed.

The harness's Direct3D 12 trace shader reads and writes the hit cache in one dispatch. A D3D11 dispatch
cannot bind a texture as SRV and UAV at once, so the reference shader has the schedule as two dispatches
over the same grid, chosen at compile time (`SW_TRACE_PASS`):

| Pass | Probes | Hit cache | Size as `cs_5_0` (vkd3d) |
| --- | --- | --- | --- |
| 0 | Every probe traced (no schedule) | Not used | 443 KB |
| 1 | The schedule's traced and new probes | Written (two UAVs) | 451 KB |
| 2 | The schedule's relit probes | Read (two SRVs) | 830 KB |

Pass 2 holds the tracer twice (a relit ray with nothing cached is traced). vkd3d compiles
passes 0 and 1 in about a minute each and pass 2 in about five; FXC's time is unknown.

One difference from the harness: a relit ray that has nothing cached (its probe was inactive when last
traced) is traced by pass 2 but cannot be cached there, so it is traced again at each relight until its
probe's next turn in pass 1. The harness caches it at once.

**[integration]** The CPU scheduler that fills the schedule texture each frame is harness code
(`ScheduleProbes`); it is plain C++ apart from its upload and moves as it is.

### 7.4 Using the probes in the game's lighting

**[integration]** Nothing here is built for a game; the harness does the equivalent in its own Direct3D 12
indirect lighting pass.

- **Deferred-lit pixels.** The lighting pass samples the cascades with RTXGI's `DDGIGetVolumeIrradiance`
  (trilinear over 8 probes, each with a visibility test: 16 bilinear samples and 8 loads), choosing the
  finest cascade that contains the pixel and blending across cascade borders. It needs only
  `Texture2DArray` SRVs and a bilinear sampler. Its cost on D3D11 at the game's resolution is not measured.
- **What it replaces.** The probe irradiance takes the place of the game's ambient term (in Skyrim the
  directional ambient from the weather or the interior lighting template), times albedo, times the game's
  ambient occlusion. If the game's ambient is left in as well, sky and bounce light are counted twice. The
  sky radiance given to the probes (section 4.7) should be that same ambient colour, so that an open field
  under the probes matches what the ambient term gave.
- **Forward-lit objects** (alpha-blended geometry, effects, hair, in some games foliage) have no G-buffer
  pass. Each needs the irradiance either per pixel (the same function in its shader: nine more SRVs and
  the sampler) or once per object, from a point at its centre, as an ambient colour or a set of spherical
  harmonics evaluated on the CPU from a read-back or in a small compute pass. The per-object route is
  cheaper and fits how these games already feed ambient to forward shaders. Not designed further.
- Skinned actors and wind-animated trees are lit this way too although they are not traced. A tree could
  instead be traced in its rest pose (its trunk and crown occlude and bounce roughly right; its motion is
  small against a 2 m probe spacing). Not built, not tested.

## 8. Response to change

| Change | What happens | When rays see it |
| --- | --- | --- |
| A moving object moves (it can be an instance) | Its top-level record is rewritten | Same frame |
| A moving object moves (it cannot be an instance) | Nothing until it rests | When it rests, plus a snapshot |
| An object at rest starts moving | Live word cleared; traced as an instance | Same frame |
| An object comes to rest | Stays an instance until a cell build holds it | No gap |
| An object is streamed out | Live word cleared | Same frame |
| An object that cannot be an instance is streamed in | Its cell is built in the next snapshot | Snapshot latency |
| Camera moves | New BLAS picks for instances at once; cell cuts follow lazily | Same frame; cooldown |
| Camera teleports, or the world changes | Snapshot waited for; probes cleared; cascades snap; schedule restarts | Same frame, after the wait; probes refill over 4 frames |
| A light changes | Probe hits are relit | Within 20 frames (all probes relit or traced) |
| Geometry changes near a probe | The probe's rays are traced again in its turn | Up to 125 frames |

"When rays see it" is when the traced scene is right. The lit image follows through the probes'
hysteresis, which these rows do not include. The latencies in the last two rows were derived from the
schedule's settings, not measured, and assume no probes are new: while the camera moves, new probes take
their traces first and the round robin for the rest slows by that much.

## 9. Measurements

> **Status of the numbers (read first).** The work was handed over before the final measurement run.
> Sections 9.2 to 9.10 hold the timings and images of the build **before** review round 2. Since then the
> probe ray shading changed on both the hardware and the software path (bounce light from all cascades, the
> far field past a ray's end, one shadow ray for all local lights), and a full update became 16 to 40%
> dearer on both: section 9.14 has the three timings taken after the change. Every table in 9.2 to 9.10
> must be re-run (`tools/tests/finalbatch2.sh`, `docs/Handover.md`). Sections 9.11 to 9.15 are from builds
> after round 2 and say which.

### 9.1 Setup and method

- Machine: Apple M5, 10 cores, 16 GB. The harness is a Direct3D 12 program running under Apple's Game
  Porting Toolkit (D3D12 translated to Metal). **No run was made on a Direct3D 11 device or on a Windows
  GPU.** "Hardware" below is DXR as translated to Metal ray tracing on this GPU.
- Scenes:
  - *Sponza*: 262,267 triangles, one moving emissive cube.
  - *100 Sponzas*: a 10 x 10 grid of copies, 26 million triangles.
  - *Pile*: the same 100 copies packed 12 m apart and each turned at random, so every building overlaps
    its neighbours.
  - *20k clutter*: Sponza plus 20,000 boxes of mixed sizes scattered through it, 5% of them moving unless
    stated.
- Probe load: 5 cascades of 16 x 8 x 16 probes, 256 rays each: 2.62 million probe rays for a full update.
  Probe classification is on, and an inactive probe traces only its 32 fixed rays, so the rays actually
  traced are fewer than that in every scene; the count was not logged.
- **Cost of a trace pass.** GPU timestamps are not available under the toolkit, so the cost is derived: the
  trace pass is repeated 4 times and 8 times a frame (`RTXGI_TRACE_REPEAT`), each run's frame time is
  averaged over frames 400 to 1000, and the difference is divided by 4. The frame times are the harness's
  rolling averages as logged every 100 frames.
- **Noise.** Five configurations were run twice on the final build; the two results differ by 0.8% at
  most (section 9.3). Differences under 3% are not treated as real below.
- **What is compared.** Software traces the level-of-detail cut and leaves out size-culled objects; hardware
  traces every triangle of every instance. These are the two systems as they would ship, not two
  traversals of the same scene.
- All software numbers are the D3D11-rules path (kernel through fixed registers, baked attributes, update
  passes under `RTXGI_DDGI_SM50`) unless stated.

### 9.2 What a frame pays (prioritised updates on, the default)

Milliseconds per trace pass with the schedule of section 7.1 (about 21,000 probe rays traced and 110,000
cached hits relit), and the whole frame of the harness at 1804 x 1044 with four such passes.

| Scene | Software, per pass | Hardware, per pass | Software frame | Hardware frame |
| --- | --- | --- | --- | --- |
| Sponza | 0.42 | 0.95 | 13.1 | 15.5 |
| 100 Sponzas | 0.48 | 1.05 | 13.8 | 16.0 |
| Pile | 0.67 | 0.84 | 14.3 | 19.2 |
| 20k clutter, 5% moving | 0.47 | 0.98 | 15.3 | 19.3 |

Reading:
- With the schedule on, a software trace pass costs 0.42 to 0.67 ms and is not slower than the
  hardware pass in any of the four scenes. The hardware pass has costs that do not shrink with the number
  of rays (five `DispatchRays` over the full ray grids); they were not separated.
- The frame columns are not a like-for-like comparison: in hardware mode the harness also builds the DXR
  acceleration structures and renders primary visibility differently.

### 9.3 A full update, software against hardware

Milliseconds for one trace pass with the schedule **off**: every probe traced. This is the stress case and
the cost of the frame after a teleport, not what a frame pays.

| Scene | Software | Hardware | Ratio |
| --- | --- | --- | --- |
| Sponza | 3.35 | 2.56 | 1.31 |
| 100 Sponzas | 7.56 | 4.93 | 1.54 |
| 100 Sponzas, each turned at random about its own centre | 8.89 | 5.32 | 1.67 |
| 100 Sponzas, the whole world turned 45° | 10.25 | 5.76 | 1.78 |
| Pile | 19.29 | 4.78 | 4.04 |
| 20k clutter, all at rest | 5.34 | not run | |
| 20k clutter, 5% moving | 6.17 | 2.76 | 2.24 |
| 20k clutter, 5% moving and resting in turn (3 s rests) | 6.31 | not run | |
| 20k clutter, all 20,000 moving | 6.75 | not run | |
| 20k clutter, 5% moving, every box turned at random | 8.15 | 2.84 | 2.87 |

Repeats on the same build: Sponza 3.35 and 3.38; 100 Sponzas 7.56 and 7.55; 20k clutter
6.17 and 6.21; hardware Sponza 2.56 and 2.58; hardware 100 Sponzas 4.93 and 4.93.

Reading: a full software update costs 1.31 times hardware on a single building, about 1.5 to 1.8
times on the grids of buildings, 2.2 to 2.9 times on dense clutter, and 4.04 times on the
pile.

### 9.4 Where the time goes (100 Sponzas, full update)

The same measurement with parts of the hit shading compiled out (`RTXGI_SW_PROFILE`).

| Variant | ms | Share of the full cost |
| --- | --- | --- |
| Everything | 7.55 | |
| No shadow rays (no direct light) | 5.98 | shadow rays and direct light: 21% |
| No probe irradiance at the hit | 5.73 | irradiance lookup: 24% |
| Neither | 4.30 | probe ray traversal, baked surface, stores: 57% |

- The irradiance lookup (8 probes, 16 bilinear samples) is the SDK's and is paid by the hardware path too.
- The probe rays alone cost about what the hardware path costs in total (4.93 ms).
- Traversal work per camera ray, from a debug view that counts it (Sponza and the grids: 18 node visits, 8
  triangle tests, 1 BVH entered on average; the pile: 33, 14 and 4.6).

### 9.5 Rotation, overlap, and what was tried

Turning geometry away from the world axes, or overlapping it, costs software tracing more than hardware.

- Large objects (own cells, object-space BVHs): +18% when each building is turned at random (hardware
  +8%); +36% when the whole world is turned 45° so that every building's world-space box overlaps
  its neighbours (hardware +17%).
- Small clutter (merged world-space cells): +32% when every box is turned at random (hardware
  +3%). The cause was not isolated: the turned boxes also change which triangles the cut keeps.
- **The pile** costs 2.6 times the grid in software and 0.97 times in hardware. It is a dense scene
  rather than a top-level failure: merging all 100 buildings into 9 world-space cells or into one BVH did
  not help (17.1 and 18.0 ms on the build before the final one, against 16.6 to 19.3 for own cells), and
  neither did a coarser cut (14.8 ms with a third of the triangles). The pile was also the noisiest scene:
  two runs of the same configuration gave 16.6 and 19.3.
- Keeping whole node groups on the traversal stack instead of re-reading the parent node on every pop:
  2 to 3% faster on three scenes (Sponza 3.47 to 3.36, 100 Sponzas 7.73 to 7.58, clutter 6.37 to 6.21).
  Kept, though at the noise threshold.

### 9.6 Alpha testing (100 Sponzas, full update)

| Mode | Path | ms |
| --- | --- | --- |
| Always opaque | D3D11 | 7.38 |
| Baked coverage, threshold 0.5 | D3D11 | 7.74 |
| Baked coverage, blue noise dither (default) | D3D11 | 7.65 |
| Real texture sampled at the hit | D3D12 only | 7.61 |

The modes are within 5% of each other, which is at the noise threshold: this scene has little
alpha tested geometry left at this level of detail. A foliage-heavy scene was not measured.

### 9.7 D3D11 path against the optional D3D12 path (full update)

| Scene | D3D11 path (baked, fixed registers) | D3D12 path (textured hits, bindless) |
| --- | --- | --- |
| Sponza | 3.35 | 3.38 |
| 100 Sponzas | 7.56 | 7.51 |

No difference beyond noise.

### 9.8 Image difference (Sponza, final lit frame)

Mean absolute difference per channel on a 0 to 255 scale, same camera and frame number, UI area excluded.

| Pair | Mean | Pixels differing by more than 16 |
| --- | --- | --- |
| Software D3D11 path against hardware | 1.21 | 0.97% |
| Software D3D12 textured path against hardware | 1.03 | 0.98% |
| Software D3D11 path against software D3D12 textured path | 0.43 | 0.01% |
| Hardware against itself 20 frames later (the cube has moved) | 4.50 | 6.01% |
| Update passes under `RTXGI_DDGI_SM50` against the SDK's original (frames 900 and 920) | 0.03 | 0.00% (largest 20) |
| The same with prioritised updates on (an earlier run of the final shaders) | 0.09 to 0.14 | 0.00% (largest 8) |
| The SDK's original path before and after the restructuring | 0 | 0 (identical) |
| Whole-texel ray stores in the trace against partial ones, schedule off and on | 0 | 0 (identical) |

- The harness renders primary visibility differently in hardware mode, which accounts for part of the
  first two rows.
- The `RTXGI_DDGI_SM50` rows are not zero and **the cause is not established**. One reviewer's hypothesis:
  the original path's border texels lag the interior by a frame on this platform and the restructured
  one's do not. Not tested.
- The software rows are the configurations with the schedule **off** (`x-s-lod`, `x-s-tex`, `x-s-dxr`)
  except where a row says otherwise. Software against hardware with the schedule on, and any outdoor
  view, are in `finalbatch2.sh` and not yet run.
- Only this one indoor view was compared. From inside the central building, the 100 Sponzas scene renders
  the same as the single building (largest difference 1/255), so that view does not test distant level of
  detail.

### 9.9 Level of detail and memory

- At `clusterError` 4, the building the camera stands in is traced with 34,652 of its 262,267 triangles.
  All 100 Sponzas together are traced with 78,891 triangles; the pile with 186,787.
- The Sponza DAG has 523,981 triangles over 12 levels in 4,707 clusters. Its baked attributes are 12.6 MB.
- GPU arena in use: 1 MiB of nodes and triangles for Sponza, 4 to 8 MiB for 100 Sponzas, 11 MiB for the
  pile, 15 MiB for 20k clutter (48 bytes per triangle plus nodes).
- Probe textures at the test's sizes (5 cascades of 2,048 probes, 256 rays): ray data 8.4 MB a cascade
  and the two hit caches 16.8 MB a cascade, 126 MB in all; irradiance and distance 0.5 and 2 MB a
  cascade. (Computed from the formats, not read from the device.)

### 9.10 Response to a moving world (CPU side)

Whole frames of the harness with one trace per frame and prioritised updates off. Ranges are over the seven
100-frame windows from frame 400 to frame 1000. "Frame thread" is the time the frame thread spends on the
traced scene each frame (state gathering, snapshot launch and publish, top level), measured around those
calls; it is the figure that shows a hitch, because frame intervals under the toolkit are bimodal (median
3 ms, 95th percentile 72 ms) whatever the scene does.

| Test | Snapshots / cells rebuilt per 100 frames | Slowest snapshot (worker threads) | Uploaded per 100 frames | Frame thread, mean | Frame thread, worst frame | Mean frame |
| --- | --- | --- | --- | --- | --- | --- |
| 20k clutter, nothing moves, camera still | 0 / 0 | | 0 | 0.16 ms | 0.17 to 0.18 ms | 20.6 to 20.8 ms |
| 20k clutter, 5% moving and resting in turn | 23 to 25 / 2 to 3 | 105 to 115 ms | 28 to 42 MB | 0.38 to 0.43 ms | 1.8 to 4.6 ms | 22.7 to 23.6 ms |
| Same, camera also walking 6 m back and forth | 26 to 31 / 3 to 5 | 101 to 112 ms | 31 to 46 MB | 0.42 to 0.55 ms | 1.7 to 2.3 ms | 21.1 to 23.8 ms |
| 20k clutter, all 20,000 moving | 0 / 0 | | 0 | 5.4 ms | 5.6 to 5.9 ms | 24.8 to 25.9 ms |
| 100 Sponzas, camera sweeping 160 m | 41 to 50 / 0 to 16 | 2 to 46 ms | 0 to 17 MB | 0.06 to 0.10 ms | 0.13 to 0.28 ms | 27.2 to 37.5 ms |
| Same, with streaming at a 150 m radius | 41 to 50 / 0 to 33 | 0.4 to 52 ms | 0 to 17 MB | 0.06 to 0.09 ms | 0.12 to 0.36 ms | 27.0 to 37.4 ms |
| 100 Sponzas, camera teleported 90 m and back | 1 / 5 at each jump | 43 to 57 ms | 4 MB at each jump | 0.008 ms between jumps | 45 to 59 ms at a jump (the wait) | 36.2 to 37.4 ms |

- The frame thread's worst frame with rest and wake churn is 4.6 ms, of which up to 4.0 ms is one publish
  (the copy of rebuilt cells to the arena). Uploads have no byte budget per frame: a snapshot that rebuilt
  several large cells publishes them all at once.
- The mean frame rises from 20.7 ms with nothing moving to about 23 ms with rest and wake churn. Part of
  that is the trace seeing 410 to 490 extra instances; the split was not measured.
- The sweep's mean frame varies with where the camera is (27 to 37 ms); the teleport test, with the camera
  still, sits at 36 to 37 ms.
- Without the lazy rebuild rule the rest and wake test rebuilt 16 to 19 cells and uploaded 225 to 270 MB
  per 100 frames on an earlier build. With it: 2 to 3 cells and 28 to 42 MB.
- **Latency until a streamed-in building is traced**: up to one snapshot in flight plus its own, so up to
  about 0.1 s in the 100 Sponzas test. A grid cell of clutter with 120,000 triangles takes 101 to 115 ms
  to build on one thread.

### 9.11 Teleport and world change with the schedule on

Builds after round 2; the first two rows before the round 3 fixes (scroll fold, resets before the trace).

| Test | Result |
| --- | --- |
| 100 Sponzas, camera teleported 90 m and back (`RTXGI_CAMERA_JUMP="400 90"`, `x-w-lod-ac`) | 40,960 new probe traces per jump (every probe, four times); frame thread 45.0 and 59.7 ms at the jumps (the snapshot wait); the image 2 frames after the jump against 12 frames after: mean 1.95 of 255, luminance 0.5% apart, 0.03% of pixels over 16 |
| Sponza, "world changed" with the camera still (`RTXGI_WORLD_CHANGE=400`, `x-s-lod-ac`) | 40,960 new probe traces; frames 2, 6 and 18 after against 2 before: mean 4.71, 2.65, 4.56 (the moving cube alone gives about 4.5 between such frames), luminance within 3.2% |
| The same teleport in the negative direction, final build | 40,960 new probe traces per jump; wait 59.4 ms. The camera lands outside the scene, so the image says nothing |
| Teleport 200 m, walk on 160 m, teleport back (`RTXGI_CAMERA_JUMP="300 200"` with `RTXGI_CAMERA_WALK=600`), against the same walk with no teleport, final build | **Inconclusive.** Mean 8.91, 1.30 and 3.83 at frames 640, 760 and 880, with 17.5%, 0.2% and 5.6% of pixels over 16. No pair of identical walks was run to say what two such runs differ by; the first figure is larger than the moving cube explains and must be looked at |

Before these fixes a teleport with the schedule on gave 80,128 traces per jump and fine cascades that
arrived over up to 45 frames.

### 9.12 Scale: 200,000 objects

`x-w-200k`: 100 Sponzas plus 200,000 boxes scattered over them, 0.5% moving, camera walking 160 m, arena
of 4,000,000 triangles. Final build except where stated.

| | Before the candidate list | After |
| --- | --- | --- |
| Frame thread, mean per frame | 7.8 to 8.2 ms | 0.56 to 1.26 ms |
| Frame thread, worst frame | 9.9 ms | 1.1 to 2.8 ms |
| Top level alone | 7.5 to 8.0 ms | 0.44 to 0.95 ms |

- 124 cells; 43 to 50 snapshots per 100 frames, slowest 16 to 85 ms (worker threads); 7 to 52 MB uploaded
  per 100 frames; 26 to 2,385 instances in the top level.
- The harness's whole frame is 82 to 115 ms in this test. The cause was not isolated (the harness's own
  raster pass over 200,000 objects is the likely one); the trace cost at this scale was not measured.
- **Arena full** (`x-d-200k-static`: all 200,000 boxes in one Sponza, 2.4 million triangles in one grid
  cell, default arena of 1,000,000): the cell never fits. Every snapshot rebuilds it (1.4 to 1.6 s of
  worker time) and discards it; the boxes stay instances; the top level fills to its 65,536 items and logs
  the rest as omitted; top level 28 to 29 ms a frame. The density is unrealistic, but the behaviour is the
  cliff of section 4.3. Measured before the candidate list.
- **Top level over capacity with movers** (`x-d-200k-over`): configured, not run.

### 9.13 Lights

32 point lights in a Sponza-sized box (`RTXGI_TEST_LIGHTS=32`, power 3, radius 8), `x-s-lod-ac`, build after
round 2: the one-shadow-ray lighting of section 6 against a shadow ray per light (`RTXGI_LIGHTS_ALL=1`) at
frames 900 and 920: mean 0.21 and 0.29 of 255, largest 4 and 3, luminance 0.0% apart (two frames of one run
differ by 2.39). **The cost per light count was not measured**; it is in `finalbatch2.sh`.

Known limit: the estimate is unbiased before the clamp of a hit's radiance to 1, not after. Several bright
overlapping lights with most of them occluded come out darker than the sum over all lights.

### 9.14 The far field and ray length

One trace pass, schedule off (the method of 9.1), after the far field, the all-cascade bounce and the
fixed-ray skip, before the active-probe weighting (which adds 8 loads to a ray that ends in open space):

| Scene | Before round 2 | After | |
| --- | --- | --- | --- |
| Sponza, software | 3.36 | 3.89 | +16% |
| Sponza, hardware | 2.56 | 3.65 | +43% |
| 100 Sponzas, software | 7.56 | 9.40 | +24% |

- The added cost is an irradiance lookup for every blended ray that ends without a hit, on both paths.
  Sponza's ratio of software to hardware moved from 1.31 to 1.07 because of it; that is the hardware path
  getting dearer, not the software one getting cheaper.
- With the schedule on (what a frame pays) the cost was not re-measured.
- **`ddgi.cascades.rayLength=0.5` is not measured and not checked.** The configurations exist (`x-*-h.ini`
  for timing and images, `x-k-*.ini` for a leak check: sky as the only light, camera in an enclosed aisle,
  full against half length and software against hardware). It stays at 1 until both come back clean.
- The ray length is floored at 4 probe spacings, since probe blending keeps distances up to 2.6.

### 9.15 Correctness and compile checks

| Claim | Test | Result |
| --- | --- | --- |
| An object that wakes leaves the rays' scene at once | 4,000 boxes all moving and resting; the debug view of the traced scene with cells rebuilt only every 150 frames, against cells rebuilt at once, at three frames | 0.00 to 0.02% of pixels differ. With the live word check disabled: 0.17 to 4.45% |
| An object that rests stays traced | Same test: the two runs match while up to 3,300 objects wait as instances | As above |
| Streaming in and out does not stall or run out of room | Camera sweep with `scene.streamRadius=150`: cells in use go from 20 to 55 and back | Ran to completion; a smoke test, the image was not checked |
| A teleport does not stall or leave stale cells | Camera jumped 90 m and back in 100 Sponzas | Ran; snapshots waited for; the image was not checked |
| The update passes under `RTXGI_DDGI_SM50` give the SDK's result | Final frame against the SDK's original path | Section 9.8: mean 0.03 to 0.14 of 255 |
| The restructuring left the SDK's original path unchanged | Same frame before and after | Identical |
| The D3D11 path's shaders fit Shader Model 5.0 | `tools/check-sm50.sh`: the reference trace shader in its three passes and the six update shaders (blending for irradiance and distance, relocation and classification with their resets), fixed registers, compiled as `cs_5_0` to DXBC with vkd3d-compiler 1.17 | All nine compile, on the final code |
| The same nine shaders are whole as written | Compiled unmodified with DXC as `cs_6_0` (`RTXGI_DX11_REF_CHECK=1`) | All nine compiled on the build after round 2; not repeated after the round 3 shader changes |
| The same with Microsoft's compiler | `tools/check-fxc.bat` (FXC `cs_5_0`, and a search of each listing for feature flags a D3D11.0 device lacks) | **Written, never run** |

Limits of these checks:
- The residue of 0.00 to 0.02% in the first test was not explained.
- An earlier review described a way for an object to be traced twice across two cells. Two attempts to
  reproduce it showed no difference; the flag was then changed to be computed from each cell's own member
  list (section 4.4), which removes the mechanism described. There is no test that fails without that
  change.
- vkd3d-compiler is not FXC. It does not implement everything Shader Model 5.0 has, so the check script
  substitutes four things (two bit-scan intrinsics, struct loads from structured buffers, a struct cast,
  stores to a `groupshared` array; listed in the script). It also does not enforce FXC's rules; the thread
  sync rule in particular is followed by construction and not checked by any tool here. The `groupshared`
  substitution means the check cannot see a sync error at all.
- Whether a typed UAV load is legal is decided by the device when the shader is created, from the format
  bound; no compile here shows it. The rule is followed by construction: under `RTXGI_DDGI_SM50` with
  fixed registers no shader declares a load from a `RWTexture`, and the helpers that would are compiled
  out.
- vkd3d-compiler crashes on some valid code (a loop in `DDGIGetVolumeActiveWeight` did it; the function is
  written as eight calls for that reason) and took over ten minutes on other shapes of the cascade loop.
  A change to these shaders should be followed by the script.
- The reference trace shader (all three passes) and the fixed-register variants of the update shaders have
  been compiled and never executed.
- The reference trace shader tests for NaN by the exponent bits, because FXC removes `isfinite` and `isnan`
  unless it is given `/Gis`. The harness's own shaders use `isfinite` and are compiled by DXC.

## 10. Not solved, not verified

**Not verified**

1. **No Direct3D 11 device has run this.** The harness is Direct3D 12. The D3D11 claim rests on: the kernel
   and the update passes' logic running in the harness; the fixed-register variants compiling as `cs_5_0`
   with vkd3d; and the rules of section 1 being followed by construction.
2. **Nothing has been compiled with FXC.** FXC could not be run in this environment. Its compile time for
   the nested traversal loops is unknown, and it may want `[loop]` or `[fastopt]` attributes or reject
   something vkd3d accepts. `tools/check-fxc.bat` is the check to run on Windows; it has itself never run.
3. **The D3D11 bindings have never executed** (the reference trace shader and its two-dispatch schedule;
   the update passes with SRV copies).
4. **All timings are from one Apple GPU through a translation layer.** The software to hardware ratio on
   desktop GPUs is unknown and could be better or worse.
5. **One image comparison, one indoor view, taken before the round 2 shading changes.** No outdoor view,
   no view chosen to stress distant level of detail or foliage, none with the schedule on against
   hardware.
6. **No foliage-heavy scene**, so the alpha modes are not separated by the data.
7. **Scale is synthetic.** 100 Sponzas has 100 objects of one mesh; 20k clutter has 20,000 objects of one
   mesh in two grid cells. A real exterior has thousands of distinct meshes. Preprocessing throughput, the
   disk cache, mesh data allocation and arena fragmentation over hours of play are untested.
8. **Many lights: the image is checked, the cost is not** (section 9.13). The light loop is over every
   light in the scene; a per-hit light list is not built.
8a. **The far field is not checked for leaks**, and its cost with the schedule on is not measured (section
   9.14). `ddgi.cascades.rayLength` under 1 is unmeasured and unchecked.
8b. **The teleport-then-walk comparison is inconclusive** (section 9.11).
8c. **Every table in 9.2 to 9.10 predates the round 2 shading changes** and must be re-run.

**Not solved**

9. **A full software update is 1.31 to 4.04 times slower than hardware here**
   (section 9.3). The prioritised schedule hides this in steady state (section 9.2) but not after a
   teleport or in the first frames of a new area, when every probe is new and is traced over the budget.
10. **The D3D11 integration is unwritten beyond its shaders**: the SDK has no D3D11 backend (resources,
    copies, dispatches); the game-side lighting pass, the mesh data allocator, the bake for terrain and
    texture sets, the interior sky rule and the light cap are designs only.
11. **Stream-in pop-in.** Architecture streamed in is not traced until its cell is built (about 0.1 s in the
    test).
12. **A large moving object with no prebuilt BLAS is traced at its old place until it rests** (section 4.5).
13. **A busy grid cell is rebuilt whole.** A 64 m cell with 120,000 triangles costs 101 to 115 ms of one
    worker core per rebuild, at most every 30 frames. There is no refit or partial rebuild.
14. **Frame-thread costs are not budgeted.** The top level is rebuilt whole every frame over its candidates
    (5.4 ms with 17,600 moving instances), a pass over every object runs on each frame in which an object
    changed state or a snapshot was applied (inside the 0.6 to 1.3 ms at 200,000 objects), and a publish
    uploads everything a snapshot rebuilt (up to 4.0 ms seen).
14a. **A cell that does not fit the arena is rebuilt and discarded at every snapshot** (section 9.12). No
    fallback to a coarser cut.
15. **Capacity limits are fixed and a stack overflow is silent** (section 4.8).
16. **Geometry changes reach a probe only when it is next traced**, up to 125 frames with the default
    schedule; light changes within 20. Nothing raises the priority of probes near a changed object.
16a. **The hardware path does not clear probes on a teleport or a world change**; only the software path's
    cells detect one. Comparisons across a jump differ by design.
16b. **The hit cache holds one normal.** The harness's trace shades with the geometric normal for the
    irradiance and caches the shading normal; a relit hit uses the cached one for both.
16c. **The integration must bump an object's `version` and the global epoch on every change to an object at
    rest, including when an object slot is reused**: cells, live words and the candidate list key on
    (index, version) and on the epoch alone.
16d. **The harness's older tracers** (`SoftwareRayGen.hlsl`: screen rays, debug views) keep their own
    traversal stack and were not brought in line with the kernel.
17. **Skinned and wind-animated geometry** neither occludes nor bounces light.
18. **A dark trail near the moving emissive cube** has been seen in the harness with both hardware and
    software tracing. It is a probe-update artefact, not a tracing one, and is not fixed.

## 11. Optional Direct3D 12 paths

With `app.dx11Compatible=0` the same kernel reads its inputs from the harness's bindless arrays, and two
things become available: **[built]**

- **Textured hits** (`clusterBaked=0`): the hit samples the real material textures instead of the baked
  attributes.
- **Textured alpha test** (`clusterAlpha=0`): the alpha test samples the real texture at the hit.

Neither is faster or measurably different in the image here (sections 9.7, 9.8). On a D3D11.3 device with
`TypedUAVLoadAdditionalFormats`, the copies of section 7.2 could be dropped for the formats the device
reports; also optional, not built.

Hardware ray tracing (DXR) remains the harness's reference path and is what "hardware" means in section 9.

## 12. Review history

Three rounds so far. **The reviewers have not agreed**: round 2's design reviewer disagreed, round 3's code
reviewer disagreed, and the fixes made in answer to round 3 have not been reviewed. No design or numbers
review has seen this version of the document.

Round 3 (code only, on the changes since round 2): disagreed, three blocking bugs, all then fixed:

- The teleport's scroll snap left a cascade's scroll offsets outside one grid width, which the SDK's
  `ScrollReset` and the shaders' probe indexing do not handle: the cascade would jump away from the camera
  later, and a jump in a negative direction broke indexing at once. Fixed: whole widths are folded into the
  origin (`DDGIVolume.cpp`).
- The far field returned black where the coarser cascade's probes around the ray's end were inactive (any
  ray into open sky). Fixed: section 5.
- A sky brighter than 1 in a channel wrapped in the 10-bit ray data. Fixed: clamped.
- Also in answer: relocation and classification are reset before the jump frame's rays (the SDK's two
  functions take `resetOnly`); the jump flag is cleared whether or not the cluster path is on; the ray
  length floor.
- It found the 200,000-object change (culled marks, candidate list) correct.

Round 2 (design and code reviewers). Code: agreed, no bug on the default path. Design: disagreed, six
blocking points:

1. Teleport with the schedule on was wrong (cleared probes kept as valid; cascades arriving over many
   frames). Fixed and tested: sections 4.7, 9.11.
2. Bounce light only from the tracing cascade; sky past a ray's end. Fixed: section 5. Not yet compared
   against hardware outdoors.
3. The D3D11 check cannot detect the rules it stands for. Partly answered: section 9.15 says what each
   check can and cannot see; `tools/check-fxc.bat` is written for a Windows machine. Open.
4. Frame-thread work grew with every object. Measured (8 ms at 200,000) and fixed (section 9.12).
5. Sizing left out the BLAS triangles, the BLAS builds and the probe textures. Corrected: sections 3, 4.8,
   9.9.
6. A shadow ray per light. Fixed: section 6; cost not measured.

Round 1 (three reviewers: design, code, numbers) did not agree. What changed in answer:

- Design: the D3D11 status of the probe update passes (section 7.2, new code); what a traced object is
  (4.1); teleports (4.7, new code); moving objects without BLASes (4.5, new behaviour); capacity and mesh
  data (4.8); lights (6); using the probes (7.4); the pile scene (9.3, 9.5).
- Code: the stale flag computed per cell from its members; the snapshot applied before the top level is
  built; arena and cell table failures retried; left-out instances counted; objects beyond the live word
  table kept out of cells; one predicate for "can be an instance"; one camera point for culling; live
  words cleared on scene reload; the statics list copied only on change.
- Numbers: every table recomputed from logs of one build; repeats run and a noise threshold stated; the
  frame-spike claim replaced by frame-thread timings (9.10); the cost split (9.4); the schedule measured
  (9.2); figures with no surviving log marked as such.
