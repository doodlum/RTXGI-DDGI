// ---[ Split Radiance Cascades (RTXGI_SRC) ]---
// After Freeman, Sannikov and Pitt-Francis, "Split Radiance Cascades" (and entropylost/chandra), with the three merge
// fixes (the per child transmittance product, per child counts, plain trilinear weights) and the voxel clipmap as the
// tracer. Included by ProbeTraceRGS.hlsl's sweep passes (SWSweepRW is the cascades' buffer).
//
// Probes: world grid points, in a hash per cascade j, keyed by (grid point, LOD l, the surface's normal axis nb).
// Cascade j of LOD l: spacing SRC_SPACING 2^(l+j), 32 4^j directions (8 2^j azimuths x 4 2^j equal area bands of y),
// its interval [b_j, b_j+1) 2^l along a ray, b_j = SRC_L0 SRC_SPACING (4^j - 1) / 3 (the last one open ended: the sky).
// A pixel's LOD keeps its probes about SRC_PX pixels apart on screen.
//
// Rays (SrcTrace): one per pixel, uniform over its hemisphere, traced from its surface through the clipmap. Split: in
// each cascade it reaches, a sample of that interval (its hit's radiance, or passed through) is added to one of the 8
// grid points around the pixel (chosen with the trilinear weights as odds), in the bin of its direction, counted per
// child (the next cascade's bin within it).
// Resolve (SrcResolve): each bin's samples blended into its history, per child: its transmittance T_c (passed / all),
// and the bin's hit radiance (L, over the hits). Merge (SrcLinks, SrcMerge, coarsest first): a bin's radiance from the
// probe, M_j(b) = 1/4 sum_c [ (1 - T_c) L(b) + T_c M_j+1(c) ], M_j+1 trilinear between the next cascade's probes (those
// there, weights renormalised). SrcSH: cascade 0's merged radiance as L2 spherical harmonics, per probe. SrcGather: a
// pixel's irradiance from its 8 cascade 0 probes (two LODs, blended, near a change of LOD).

// ---[ World space (SRC_WORLD 1, RTXGI_SRC_WORLD) ]---
// Radiance cascades without the screen: each LOD l a camera centred grid as a DDGI cascade's (SRC_WX x SRC_WY x SRC_WX
// probes, spacing SRC_SPACING 2^l, scrolled with the camera), cascade j of it at half the density and four times the
// directions a step, the coarser cascades' grids a little wider (their margins: each finer probe's 8 coarser ones).
// Every probe traces its own bins' intervals (SrcTraceWorld): a bin every SRC_WFRAC frames, the frame's bins the same
// for all probes (and the same direction in the bin: neighbouring probes march parallel rays, the sweep's coherence);
// new probes all their bins at once (DDGI with prioritised updates' "new probes in full"). The probes' samples start
// at the probe, so: no normal axis split, no planes; a pixel's probes weighted as DDGI's: towards its normal, and by
// visibility, from each cascade 0 bin's mean hit distance (SrcWorldWeight), and probes inside geometry (most of their
// rays hit back faces) left out.
#ifndef SRC_WORLD
#define SRC_WORLD 0
#endif
#if SRC_WORLD
#ifndef SRC_SPACING
#define SRC_SPACING 2.f       // (as DDGI's cascade 0)
#endif
#ifndef SRC_L0
#define SRC_L0 2.f            // cascade 0's interval, in spacings (past a pixel's farthest probe, sqrt 3: its visibility)
#endif
#ifndef SRC_LODS
#define SRC_LODS 5u           // (as DDGI's cascades)
#endif
#ifndef SRC_H0_LOG2
#define SRC_H0_LOG2 14u       // (cascade j: 2^(14-j) slots)
#endif
#ifndef SRC_NB_CASCADES
#define SRC_NB_CASCADES 0u
#endif
#ifndef SRC_PLANE
#define SRC_PLANE 0
#endif
#ifndef SRC_YOUNG_MAX
#define SRC_YOUNG_MAX 0u
#endif
#ifndef SRC_NMAX
#define SRC_NMAX 8u           // (world: a bin's ray every SRC_WFRAC frames; 8 samples react faster than DDGI's hysteresis 0.97, as smooth)
#endif
#ifndef SRC_WX
#define SRC_WX 16u
#endif
#ifndef SRC_WY
#define SRC_WY 8u
#endif
#ifndef SRC_WFRAC
#define SRC_WFRAC 4u          // a bin traced every this many frames
#endif
#ifndef SRC_WNEW
#define SRC_WNEW 2u           // frames a probe is new (all its bins traced)
#endif
#ifndef SRC_WVIS
#define SRC_WVIS 1            // the visibility weight (0: off, testing)
#endif
#ifndef SRC_WVIS_BIAS
#define SRC_WVIS_BIAS 0.5f    // (spacings) a pixel this far past its bin's mean hit distance still counts as seen (the bins are wide cones)
#endif
#ifndef SRC_WVIS_VAR
#define SRC_WVIS_VAR 0.1f     // (spacings squared) the Chebyshev falloff past that
#endif
#ifndef SRC_WBEHIND
#define SRC_WBEHIND 0         // probes behind the surface's plane (they can't see its front) weigh almost nothing
#endif
#ifndef SRC_WJITTER
#define SRC_WJITTER 1u        // a bin's ray in it: 0 its centre (the same each time), 1 random each time, n > 1 a cycle of n fixed ones
#endif
#ifndef SRC_WLIGHT_FIXED
#define SRC_WLIGHT_FIXED 0    // (testing) the hit's light sample the same each time
#endif
#ifndef SRC_WDECOR
#define SRC_WDECOR 1          // each probe its own jitter in a bin (noise that neighbours average out, not shared flicker)
#endif
#ifndef SRC_WBACK_N
#define SRC_WBACK_N 128u      // the back face share's history, in rays
#endif
#ifndef SRC_WBACK_SOFT
#define SRC_WBACK_SOFT 1      // the weight fades from SRC_WBACK to twice it (not cut: no on/off flicker)
#endif
#ifndef SRC_WRELOC
#define SRC_WRELOC 2          // probe relocation: 0 off, 1 DDGI's (out of geometry, off surfaces), 2 also towards the nearest surface (near field)
#endif
#ifndef SRC_WBACK
#define SRC_WBACK 0.25f       // a probe whose cascade 0 rays hit back faces more often than this: inside geometry
#endif
#endif

#ifndef SRC_NC
#define SRC_NC 4u
#endif
#ifndef SRC_H0_LOG2
#define SRC_H0_LOG2 16u
#endif
#ifndef SRC_SPACING
#define SRC_SPACING 0.35f
#endif
#ifndef SRC_L0
#define SRC_L0 0.5f
#endif
#ifndef SRC_PX
#define SRC_PX 16.f
#endif
#ifndef SRC_ALIVE
#define SRC_ALIVE 120u        // frames a probe stays without a sample
#endif
#ifndef SRC_NMAX
#define SRC_NMAX 32u          // the history's samples (per child, and the hit radiance's)
#endif
#ifndef SRC_LODS
#define SRC_LODS 4u
#endif
#ifndef SRC_SEG_LEVEL
#define SRC_SEG_LEVEL 0u      // voxel levels coarser per cascade (0: one ray at the start's level; 1 measured darker: coarse voxels over-occlude)
#endif
#ifndef SRC_SEG_SKIP
#define SRC_SEG_SKIP 0u       // cascades traced at the start's level before coarsening
#endif
#ifndef SRC_NB_CASCADES
#define SRC_NB_CASCADES 2u    // cascades whose probes are split by the surface's normal axis (the coarser: one probe, nb 6)
#endif
#ifndef SRC_PROFILE
#define SRC_PROFILE 0         // timing: 1 no deposits, 2 no hit shading, 4 rays end at 10 m
#endif
#ifndef SRC_COHERENT
#define SRC_COHERENT 1        // the frame's 16 shared directions (SrcTrace)
#endif
#ifndef SRC_BUDGET
#define SRC_BUDGET 4          // a ray's odds of reaching cascade j, SRC_BUDGET^-j (0: every ray to the end)
#endif
#ifndef SRC_AGG
#define SRC_AGG 0             // deposits combined across the wave first (1: measured slower, the probes in a wave go one by one)
#endif
#ifndef SRC_STRIDE
#define SRC_STRIDE 4u         // a ray per SRC_STRIDE x SRC_STRIDE pixels (SRC_COHERENT)
#endif
#ifndef SRC_SH_IN_MERGE
#define SRC_SH_IN_MERGE 1     // cascade 0's SH made in its merge (no SrcSH pass)
#endif
#ifndef SRC_LISTS
#define SRC_LISTS 1           // the live probes listed (SrcCompact) and their passes dispatched indirectly, over them alone
#endif
#ifndef SRC_WARM
#define SRC_WARM 8u           // a newborn probe starts from its coarser LOD's (counts capped at this; 0: from nothing)
#endif
#ifndef SRC_FUSE_LINKS
#define SRC_FUSE_LINKS 1      // (SRC_LISTS) the links made in the resolve, no SrcLinks pass
#endif
#ifndef SRC_GATHER_SUM
#define SRC_GATHER_SUM 1      // the gather sums its probes' SH and evaluates once
#endif
#ifndef SRC_UNKNOWN
#define SRC_UNKNOWN 1         // bins never sampled are unknown (left out of the merge), not open
#endif
#ifndef SRC_DECAY
#define SRC_DECAY 24u         // history counts lose a quarter every this many frames (0: never; 24 matches DDGI's hysteresis 0.97 reaction)
#endif
#ifndef SRC_WCAP
#define SRC_WCAP 3u           // a bin with history: a frame's samples weigh at most as against this many (0: off)
#endif
#ifndef SRC_FILL_N
#define SRC_FILL_N 4u         // the unknown fill blended in for bins with fewer samples than this (all children), not switched (0: switched)
#endif
#ifndef SRC_DECAY_CEIL
#define SRC_DECAY_CEIL 1u     // 1: the decay rounded up, so a bin no longer sampled reaches 0 (unknown, refilled from its neighbours and parent) in ~11 decays; 0: rounded down (stops at 3, keeps its old light)
#endif
#ifndef SRC_YOUNG_MAX
#define SRC_YOUNG_MAX 16384u  // newly seen probes' pixels given catch-up rays a frame at most (0: none)
#endif
#ifndef SRC_YOUNG_RAYS
#define SRC_YOUNG_RAYS 8u     // catch-up rays a listed pixel
#endif
#ifndef SRC_YOUNG_W
#define SRC_YOUNG_W 0.1f      // a pixel's probes young below this gather weight
#endif
#ifndef SRC_PLANE
#define SRC_PLANE 1           // probes weighted by whether their samples came from the pixel's plane (leaks)
#endif
#ifndef SRC_PLANE_VAR
#define SRC_PLANE_VAR 0.01f   // (SRC_PLANE) the planes' least variance, in spacings squared
#endif
#ifndef SRC_DEBUG
#define SRC_DEBUG 0
#endif
#ifndef SRC_CLAMP
#define SRC_CLAMP 64.f        // a sample's radiance at most
#endif
#ifndef SRC_BOUNCE_LODS
#define SRC_BOUNCE_LODS 3u    // (SRC_BOUNCE 2) LODs a hit looks through for probes
#endif
#ifndef SRC_BOUNCE
#define SRC_BOUNCE 2          // a ray hit's own indirect light, from the cascade 0 probe nearest it (last frame's)
#endif

#define SRC_H0          (1u << SRC_H0_LOG2)
#define SRC_NB          (SRC_H0 * 32u)                    // bins per cascade (each cascade: H0 / 4^j probes x 32 4^j)
#define SRC_STATS_OFF   0u
#define SRC_SLOT_BYTES  16u                               // key (2 words), last frame sampled, frame born
#define SRC_LINK_BYTES  32u                               // the next cascade's 8 probes around (their slots)
#define SRC_HIST_BYTES  16u
#define SRC_ACC_BYTES   (SRC_WORLD ? 24u : 20u)           // (world: and the hit distances' sum)
#define SRC_MERGE_BYTES 8u
#define SRC_SH_BYTES    64u

uint SrcH(uint j) { return SRC_WORLD ? (SRC_H0 >> j) : (SRC_H0 >> (2u * j)); }  // (world: its margins, more probes a cascade)
uint SrcB(uint j) { return 32u << (2u * j); }
uint SrcNBj(uint j) { return SrcH(j) * SrcB(j); }      // (bins of cascade j: SRC_NB, or world, more)
uint SrcCascadeBytes(uint j) { return SrcH(j) * (SRC_SLOT_BYTES + SRC_LINK_BYTES) + SrcNBj(j) * (SRC_HIST_BYTES + SRC_ACC_BYTES + SRC_MERGE_BYTES); }
uint SrcBase(uint j)
{
    uint at = 256u;
    for (uint i = 0u; i < j; i++) at += SrcCascadeBytes(i);
    return at;
}
uint SrcSlotOff(uint j)  { return SrcBase(j); }
uint SrcLinkOff(uint j)  { return SrcBase(j) + SrcH(j) * SRC_SLOT_BYTES; }
uint SrcHistOff(uint j)  { return SrcLinkOff(j) + SrcH(j) * SRC_LINK_BYTES; }
uint SrcAccOff(uint j)   { return SrcHistOff(j) + SrcNBj(j) * SRC_HIST_BYTES; }
uint SrcMergeOff(uint j) { return SrcAccOff(j) + SrcNBj(j) * SRC_ACC_BYTES; }
uint SrcSHOff()          { return SrcBase(SRC_NC); }
uint SrcListOff(uint j)
{
    uint at = SrcSHOff() + SRC_H0 * SRC_SH_BYTES;
    for (uint i = 0u; i < j; i++) at += SrcH(i) * 4u;
    return at;
}
uint SrcYoungOff() { return SrcListOff(SRC_NC); }
// (cascade 0 probes' planes: 16 B a slot: this frame's sums (offset, offset squared, count), then the running mean
// and mean square (halves) of where along the probe's normal axis its samples came from, in its spacings)
uint SrcPlaneOff() { return SrcYoungOff() + SRC_YOUNG_MAX * 4u; }
// (world: 32 B a slot: this frame's back face hits, hits, closest front face hit, closest back face hit (each (distance << 6) | bin),
// the running back face share (half), the relocation offset (3 halves, in spacings))
#define SRC_PLANE_BYTES (SRC_WORLD ? 32u : 16u)
// (world, SRC_WRELOC: a cascade 0 probe's relocation offset, in its spacings, from its slot's record at pbase)
float3 SrcWorldOffsetOf(uint pbase)
{
    const uint2 o = SWSweepRW.Load2(pbase + 20u);
    return float3(f16tof32(o.x), f16tof32(o.x >> 16), f16tof32(o.y));
}
#define SRC_COUNT_OFF   64u                               // live probes per cascade (SrcCompact)
#define SRC_ARGS_OFF    128u                              // per cascade: its bins' dispatch, its probes' (3 words each)

// (a linear launch over a 2D dispatch: rows of DispatchRaysDimensions().x threads)
uint SrcIndex() { return DispatchRaysIndex().y * DispatchRaysDimensions().x + DispatchRaysIndex().x; }
// (its own frame count, in its buffer, one a frame: the app's frameNumber restarts when the camera moves, and ages
// and births counted on it would then be wrong)
#define SRC_FRAME_OFF   248u
#define SRC_YOUNG_COUNT_OFF 244u                          // pixels the gather listed for catch-up rays (SrcTraceYoung)
uint SrcFrame() { return SWSweepRW.Load(SRC_FRAME_OFF) + 2u; }

uint SrcHash(uint x)
{
    x ^= x >> 16; x *= 0x7FEB352Du; x ^= x >> 15; x *= 0x846CA68Bu; x ^= x >> 16;
    return x;
}
float SrcRand(inout uint h) { h = SrcHash(h + 0x9E3779B9u); return float(h >> 8) * (1.f / 16777216.f); }

// ---[ Keys ]---
// x: grid x (19 bits) | grid y's low 13 << 19; y: grid y's high 6 | grid z (18) << 6 | LOD (3) << 24 | nb << 27 | 1 << 31.
// Empty (0, 0); a dead probe's (tombstone) all ones (bit 30, never a key's).
uint2 SrcKey(int3 g, uint lod, uint nb)
{
    const uint3 u = uint3(g) & 0x7FFFFu;
    return uint2(u.x | ((u.y & 0x1FFFu) << 19), (u.y >> 13) | ((u.z & 0x3FFFFu) << 6) | (lod << 24) | (nb << 27) | 0x80000000u);
}
int SrcSext19(uint v) { return int(v << 13) >> 13; }
int3 SrcKeyCell(uint2 k) { return int3(SrcSext19(k.x & 0x7FFFFu), SrcSext19((k.x >> 19) | ((k.y & 0x3Fu) << 13)), (int(((k.y >> 6) & 0x3FFFFu) << 14) >> 14)); }
uint SrcKeyLod(uint2 k) { return (k.y >> 24) & 7u; }
uint SrcKeyNb(uint2 k) { return (k.y >> 27) & 7u; }
bool SrcKeyLive(uint2 k) { return (k.y & 0xC0000000u) == 0x80000000u; }
#define SRC_TOMB 0xFFFFFFFFu

uint SrcSlotStart(uint j, uint2 k) { return SrcHash(k.x ^ SrcHash(k.y + j)) & (SrcH(j) - 1u); }
#define SRC_PROBES 16u

uint SrcFind(uint j, uint2 k)
{
    const uint mask = SrcH(j) - 1u, start = SrcSlotStart(j, k), base = SrcSlotOff(j);
    for (uint i = 0u; i < SRC_PROBES; i++)
    {
        const uint s = (start + i) & mask;
        const uint2 at = SWSweepRW.Load2(base + s * SRC_SLOT_BYTES);
        if (all(at == k)) return s;
        if (at.y == 0u) return 0xFFFFFFFFu;
    }
    return 0xFFFFFFFFu;
}

// The key's probe, made if need be (in its first free slot, empty or dead: a failed claim looks again)
uint SrcInsert(uint j, uint2 k, uint frame)
{
    const uint mask = SrcH(j) - 1u, start = SrcSlotStart(j, k), base = SrcSlotOff(j);
    for (uint attempt = 0u; attempt < 4u; attempt++)
    {
        uint freeSlot = 0xFFFFFFFFu;
        uint2 freeKey = uint2(0u, 0u);
        for (uint i = 0u; i < SRC_PROBES; i++)
        {
            const uint s = (start + i) & mask;
            const uint2 at = SWSweepRW.Load2(base + s * SRC_SLOT_BYTES);
            if (all(at == k))
            {
                if (SWSweepRW.Load(base + s * SRC_SLOT_BYTES + 8u) != frame) SWSweepRW.Store(base + s * SRC_SLOT_BYTES + 8u, frame);
                return s;
            }
            const bool empty = at.y == 0u;
            if ((empty || at.y == SRC_TOMB) && freeSlot == 0xFFFFFFFFu) { freeSlot = s; freeKey = at; }
            if (empty) break;
        }
        if (freeSlot == 0xFFFFFFFFu) return 0xFFFFFFFFu;
        uint64_t original;
        const uint64_t expect = (uint64_t(freeKey.y) << 32) | uint64_t(freeKey.x), want = (uint64_t(k.y) << 32) | uint64_t(k.x);
        SWSweepRW.InterlockedCompareExchange64(base + freeSlot * SRC_SLOT_BYTES, expect, want, original);
        if (original == expect)
        {
            SWSweepRW.Store2(base + freeSlot * SRC_SLOT_BYTES + 8u, uint2(frame, frame));
            return freeSlot;
        }
    }
    return 0xFFFFFFFFu;
}

// ---[ Directions ]---
// Cascade j's bins: 8 2^j azimuths (about y) x 4 2^j bands of y; bin = band * azimuths + azimuth
uint2 SrcDirCoords(float3 d, uint j)
{
    const uint P = 8u << j, Z = 4u << j;
    const float phi = atan2(d.z, d.x);
    const uint pi = min(uint((phi * (0.5f / PI) + 0.5f) * float(P)), P - 1u);
    const uint zi = min(uint((d.y * 0.5f + 0.5f) * float(Z)), Z - 1u);
    return uint2(pi, zi);
}
float3 SrcBinDir(uint b, uint j)
{
    const uint P = 8u << j, Z = 4u << j;
    const float y = (float(b / P) + 0.5f) * (2.f / float(Z)) - 1.f;
    const float phi = ((float(b % P) + 0.5f) / float(P) - 0.5f) * 2.f * PI;
    const float r = sqrt(saturate(1.f - y * y));
    return float3(r * cos(phi), y, r * sin(phi));
}
// Child c (0..3: band bit 1, azimuth bit 0) of cascade j's bin b, as cascade j+1's bin
uint SrcChildBin(uint b, uint j, uint c)
{
    const uint P = 8u << j;
    return (2u * (b / P) + (c >> 1)) * (2u * P) + 2u * (b % P) + (c & 1u);
}

uint SrcNb(uint nb, uint j) { return j < SRC_NB_CASCADES ? nb : 6u; }

uint SrcNormalAxis(float3 n)
{
    const float3 a = abs(n);
    const uint axis = (a.x >= a.y && a.x >= a.z) ? 0u : (a.y >= a.z ? 1u : 2u);
    return axis * 2u + (n[axis] < 0.f ? 1u : 0u);
}

// (world: the lattice offset half a cascade 0 spacing, as DDGI's grid, so that no probes lie on axis aligned floors and walls; the coarser cascades' the same, so the grids nest)
#define SRC_WORLD_OFFSET(lod) (SRC_WORLD ? (0.5f * SRC_SPACING * float(1u << (lod))) : 0.f)
#if SRC_WORLD
// (world) LOD l's cascade j grid: cells [lo, hi). Cascade 0: SRC_WX x SRC_WY x SRC_WX about the camera (snapped to its
// spacing: it scrolls); cascade j+1: the 8 coarser probes about each of cascade j's (its merge's)
void SrcWorldRegion(uint lod, uint j, out int3 lo, out int3 hi)
{
    const int3 half = int3(SRC_WX, SRC_WY, SRC_WX) / 2;
    lo = int3(floor((GetCamera().position - SRC_WORLD_OFFSET(lod)) / (SRC_SPACING * float(1u << lod)))) - half;
    hi = lo + 2 * half;
    for (uint i = 0u; i < j; i++) { lo = lo >> 1; hi = ((hi - 1) >> 1) + 2; }
}
// (its size at most)
uint3 SrcWorldDims(uint j)
{
    uint3 d = uint3(SRC_WX, SRC_WY, SRC_WX);
    for (uint i = 0u; i < j; i++) d = ((d + 1u) >> 1) + 2u;
    return d;
}
// (a point's LOD: the finest whose cascade 0 grid holds it, blended towards the next over the outer quarter)
float SrcWorldLodF(float3 p)
{
    [loop] for (uint l = 0u; l < SRC_LODS; l++)
    {
        int3 lo, hi;
        SrcWorldRegion(l, 0u, lo, hi);
        const float3 e = float3(hi - lo - 1) * 0.5f;
        const float3 g = (p - SRC_WORLD_OFFSET(l)) / (SRC_SPACING * float(1u << l)) - float3(lo) - e;
        const float q = max(max(abs(g.x) / e.x, abs(g.y) / e.y), abs(g.z) / e.z);
        if (q < 1.f) return (l + 1u < SRC_LODS) ? float(l) + saturate((q - 0.75f) / 0.25f) : float(l);
    }
    return float(SRC_LODS - 1u);
}
#endif

// The pixel's LOD (fractional): its probes SRC_PX pixels apart
float SrcLodF(float3 p)
{
#if SRC_WORLD
    return SrcWorldLodF(p);
#else
    const float dist = length(p - GetCamera().position);
    const float pixel = dist * 2.f * GetCamera().tanHalfFovY / max(GetCamera().resolution.y, 1.f);
    return clamp(log2(max(pixel * SRC_PX / SRC_SPACING, 1e-6f)), 0.f, float(SRC_LODS - 1u));
#endif
}
float SrcSpacing(uint lod, uint j) { return SRC_SPACING * float(1u << (lod + j)); }
float SrcIntervalStart(uint lod, uint j) { return SRC_L0 * SRC_SPACING * float(1u << lod) * (float(1u << (2u * j)) - 1.f) / 3.f; }

// ---[ Spherical harmonics (L2) ]---
void SrcSHBasis(float3 d, out float Y[9])
{
    Y[0] = 0.282095f;
    Y[1] = 0.488603f * d.y; Y[2] = 0.488603f * d.z; Y[3] = 0.488603f * d.x;
    Y[4] = 1.092548f * d.x * d.y; Y[5] = 1.092548f * d.y * d.z; Y[6] = 0.315392f * (3.f * d.z * d.z - 1.f);
    Y[7] = 1.092548f * d.x * d.z; Y[8] = 0.546274f * (d.x * d.x - d.y * d.y);
}
void SrcProbeSH(uint slot, uint bin, float3 M, float n);  // (below: a wave a probe)

// A probe's irradiance for normal n (its SH, 27 halves), and its weight (its samples, 0 to 1)
float4 SrcSHIrradiance(uint slot, float3 n)
{
    const uint at = SrcSHOff() + slot * SRC_SH_BYTES;
    const uint4 a = SWSweepRW.Load4(at), b = SWSweepRW.Load4(at + 16u), c = SWSweepRW.Load4(at + 32u), e = SWSweepRW.Load4(at + 48u);
    const uint w[16] = { a.x, a.y, a.z, a.w, b.x, b.y, b.z, b.w, c.x, c.y, c.z, c.w, e.x, e.y, e.z, e.w };
    float Y[9];
    SrcSHBasis(n, Y);
    const float A[9] = { PI, 2.0943951f, 2.0943951f, 2.0943951f, 0.7853982f, 0.7853982f, 0.7853982f, 0.7853982f, 0.7853982f };
    float3 E = 0.f;
    [unroll] for (uint k = 0u; k < 9u; k++)
    {
        const uint h0 = 3u * k, h1 = 3u * k + 1u, h2 = 3u * k + 2u;
        const float3 coef = float3(f16tof32(w[h0 >> 1] >> ((h0 & 1u) * 16u)), f16tof32(w[h1 >> 1] >> ((h1 & 1u) * 16u)), f16tof32(w[h2 >> 1] >> ((h2 & 1u) * 16u)));
        E += A[k] * Y[k] * coef;
    }
    return float4(max(E, 0.f), asfloat(w[15]));
}

// (SRC_PLANE) how far a cascade 0 probe's samples are on the plane of a point d along the probe's normal axis (d in
// its spacings): the Chebyshev bound from their mean and mean square, as DDGI's visibility test: a probe whose samples
// came from another surface (the far side of a wall, the next room) weighs little
float SrcPlaneWeight(uint slot, float d)
{
#if SRC_PLANE
    const uint pw = SWSweepRW.Load(SrcPlaneOff() + slot * SRC_PLANE_BYTES + 12u);
    const float mean = f16tof32(pw), m2 = f16tof32(pw >> 16);
    const float var = max(m2 - mean * mean, SRC_PLANE_VAR);
    const float e = d - mean;
    const float c = var / (var + e * e);
    return max(c * c, 0.01f);
#else
    return 1.f;
#endif
}

#if SRC_WORLD
// (world) a probe's weight for surface point p, normal n (DDGI's): towards the normal; visible: its cascade 0 bin towards
// p, the mean hit distance there (in spacings), as a Chebyshev bound; none if inside geometry (most of its rays hit back
// faces). q: the probe's position, s: its spacing.
float SrcWorldWeight(uint slot, float3 q, float s, float3 p, float3 n)
{
    const uint pbase = SrcPlaneOff() + slot * SRC_PLANE_BYTES;
    const float back = f16tof32(SWSweepRW.Load(pbase + 16u));
    if (back > 2.f * SRC_WBACK) return 0.f;
    const float backW = SRC_WBACK_SOFT ? saturate(2.f - back / SRC_WBACK) : (back > SRC_WBACK ? 0.f : 1.f);
#if SRC_WRELOC
    q += SrcWorldOffsetOf(pbase) * s;
#endif
    const float3 v = (p + n * (0.2f * s)) - q;
    const float len = max(length(v), 1e-4f);
    const float3 dir = v / len;
    const float wn = (dot(-dir, n) + 1.f) * 0.5f;
    if (SRC_WBEHIND && dot(q - p, n) < -0.05f * s) return 1e-5f;
    const uint2 bc = SrcDirCoords(dir, 0u);
    const uint hy = SWSweepRW.Load(SrcHistOff(0u) + (slot * 32u + bc.y * 8u + bc.x) * SRC_HIST_BYTES + 4u);
    const float mean = f16tof32(hy >> 16), d = len / s;
    float wv = 1.f;
    if (SRC_WVIS && d > mean + SRC_WVIS_BIAS)
    {
        const float e = d - mean - SRC_WVIS_BIAS, var = SRC_WVIS_VAR;
        wv = var / (var + e * e);
        wv = wv * wv * wv;
    }
    return max((wn * wn + 0.2f) * wv, 1e-5f) * backW;
}
#endif

// The irradiance a surface gets from cascade 0 (its LOD, its 8 probes), w: their weight
float4 SrcIrradianceLod(float3 p, float3 n, uint lod)
{
    const float s = SrcSpacing(lod, 0u);
    const float3 g = (p - SRC_WORLD_OFFSET(lod)) / s;
    const int3 cell = int3(floor(g));
    const float3 f = g - float3(cell);
    const uint nb = SRC_WORLD ? 6u : SrcNormalAxis(n);
    float3 E = 0.f;
    float W = 0.f;
    [unroll] for (uint c = 0u; c < 8u; c++)
    {
        const int3 o = int3(c & 1u, (c >> 1) & 1u, c >> 2);
        const float3 t = lerp(1.f - f, f, float3(o));
        const float w = t.x * t.y * t.z;
        if (w <= 0.f) continue;
        const uint slot = SrcFind(0u, SrcKey(cell + o, lod, nb));
        if (slot == 0xFFFFFFFFu) continue;
        const float4 e = SrcSHIrradiance(slot, n);
    #if SRC_WORLD
        const float wv = w * SrcWorldWeight(slot, float3(cell + o) * s + SRC_WORLD_OFFSET(lod), s, p, n);
    #else
        const float wv = w * SrcPlaneWeight(slot, g[nb >> 1] - float((cell + o)[nb >> 1]));
    #endif
        E += wv * e.w * e.xyz;
        W += wv * e.w;
    }
    return float4(E, W);
}


// (SRC_GATHER_SUM: the gather's probes' SH summed, weighted, and evaluated once; SH is linear)
float SrcSHAccumulate(uint slot, float w, inout float3 coef[9])
{
    const uint at = SrcSHOff() + slot * SRC_SH_BYTES;
    const uint4 a = SWSweepRW.Load4(at), b = SWSweepRW.Load4(at + 16u), c = SWSweepRW.Load4(at + 32u), e = SWSweepRW.Load4(at + 48u);
    const uint q[16] = { a.x, a.y, a.z, a.w, b.x, b.y, b.z, b.w, c.x, c.y, c.z, c.w, e.x, e.y, e.z, e.w };
    const float ww = w * asfloat(q[15]);
    [unroll] for (uint k = 0u; k < 9u; k++)
    {
        const uint h0 = 3u * k, h1 = 3u * k + 1u, h2 = 3u * k + 2u;
        coef[k] += ww * float3(f16tof32(q[h0 >> 1] >> ((h0 & 1u) * 16u)), f16tof32(q[h1 >> 1] >> ((h1 & 1u) * 16u)), f16tof32(q[h2 >> 1] >> ((h2 & 1u) * 16u)));
    }
    return ww;
}

float SrcAccumulateLod(float3 p, float3 n, uint lod, float bl, inout float3 coef[9])
{
    const float s = SrcSpacing(lod, 0u);
    const float3 g = (p - SRC_WORLD_OFFSET(lod)) / s;
    const int3 cell = int3(floor(g));
    const float3 f = g - float3(cell);
    const uint nb = SRC_WORLD ? 6u : SrcNormalAxis(n);
    float W = 0.f;
    [unroll] for (uint c = 0u; c < 8u; c++)
    {
        const int3 o = int3(c & 1u, (c >> 1) & 1u, c >> 2);
        const float3 t = lerp(1.f - f, f, float3(o));
        const float w = t.x * t.y * t.z;
        if (w <= 0.f) continue;
        const uint slot = SrcFind(0u, SrcKey(cell + o, lod, nb));
        if (slot == 0xFFFFFFFFu) continue;
    #if SRC_WORLD
        W += SrcSHAccumulate(slot, bl * w * SrcWorldWeight(slot, float3(cell + o) * s + SRC_WORLD_OFFSET(lod), s, p, n), coef);
    #else
        W += SrcSHAccumulate(slot, bl * w * SrcPlaneWeight(slot, g[nb >> 1] - float((cell + o)[nb >> 1])), coef);
    #endif
    }
    return W;
}

float3 SrcSHEvaluate(float3 coef[9], float3 n)
{
    float Y[9];
    SrcSHBasis(n, Y);
    const float A[9] = { PI, 2.0943951f, 2.0943951f, 2.0943951f, 0.7853982f, 0.7853982f, 0.7853982f, 0.7853982f, 0.7853982f };
    float3 E = 0.f;
    [unroll] for (uint k = 0u; k < 9u; k++) E += A[k] * Y[k] * coef[k];
    return max(E, 0.f);
}
// (SRC_BOUNCE 2, a ray hit's: its 8 probes at its LOD, or failing those the coarser LODs', weighted)
float3 SrcIrradianceRobust(float3 p, float3 n)
{
    uint lod = uint(SrcLodF(p) + 0.5f);
    [loop] for (uint k = 0u; k < SRC_BOUNCE_LODS && lod < SRC_LODS; k++, lod++)
    {
        const float4 e = SrcIrradianceLod(p, n, lod);
        if (e.w > 1e-4f) return e.xyz / e.w;
    }
    return 0.f;
}

// (a ray hit's: the nearest cascade 0 probe's alone)
float3 SrcIrradianceNearest(float3 p, float3 n)
{
    const uint lod = uint(SrcLodF(p) + 0.5f);
    const int3 g = int3(floor(p / SrcSpacing(lod, 0u) + 0.5f));
    const uint slot = SrcFind(0u, SrcKey(g, lod, SRC_WORLD ? 6u : SrcNormalAxis(n)));
    if (slot == 0xFFFFFFFFu) return 0.f;
    const float4 e = SrcSHIrradiance(slot, n);
    return e.w > 0.f ? e.xyz : 0.f;
}

// ---[ Passes ]---

void SrcTraceFrom(uint2 px, uint frame, uint k, bool young);

// One ray per pixel, split over the cascades
// The frame's shared directions (SRC_COHERENT): 16 on a Fibonacci sphere, turned by a random rotation each frame
float3 SrcSharedDirection(uint k, uint frame)
{
    uint hq = SrcHash(frame * 0x9E3779B9u + 17u);
    const float u1 = SrcRand(hq), u2 = SrcRand(hq), u3 = SrcRand(hq);
    const float4 q = float4(sqrt(1.f - u1) * sin(2.f * PI * u2), sqrt(1.f - u1) * cos(2.f * PI * u2), sqrt(u1) * sin(2.f * PI * u3), sqrt(u1) * cos(2.f * PI * u3));
    const float y = 1.f - (float(k) + 0.5f) * (2.f / 16.f);
    const float r = sqrt(saturate(1.f - y * y));
    const float phi = float(k) * 2.39996323f;
    return normalize(RTXGIQuaternionRotate(float3(r * cos(phi), y, r * sin(phi)), q));
}

// One ray per pixel, split over the cascades. SRC_COHERENT: each 4 x 4 tile's pixels take the frame's 16 shared
// directions (one each, which one moving on each frame), flipped into their hemispheres; the threads ordered by direction
// then tile, so that a wave marches one direction from neighbouring tiles (the sweep's coherence).
void SrcTrace()
{
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    uint w, h;
    GBufferB.GetDimensions(w, h);
    const uint frame = SrcFrame();
    const uint i = SrcIndex();
#if SRC_COHERENT
    // (SRC_STRIDE s: a ray an s x s block, its pixel moving on each frame; a tile 4 x 4 blocks)
    const uint tile = 4u * SRC_STRIDE;
    const uint tw = (w + tile - 1u) / tile, th = (h + tile - 1u) / tile, numTiles = tw * th;
    if (i >= 16u * numTiles) return;
    const uint k = i / numTiles, t = i % numTiles;
    const uint p = (k + frame * 7u + SrcHash(t)) & 15u;
    const uint sub = SrcHash(t * 16u + p + frame * 0x9E3779B9u) % (SRC_STRIDE * SRC_STRIDE);
    const uint2 px = uint2(t % tw, t / tw) * tile + uint2(p & 3u, p >> 2) * SRC_STRIDE + uint2(sub % SRC_STRIDE, sub / SRC_STRIDE);
#else
    const uint k = 0u;
    const uint2 px = uint2(i % w, i / w);
#endif
    SrcTraceFrom(px, frame, k, false);
}

// The young probes' catch-up: SRC_YOUNG_RAYS rays from each pixel the last gather listed (its probes barely sampled:
// newly seen), in random directions, deposited as any ray is (SrcCompact then empties the list). Newly seen probes are
// filled at once; the rest go on at the frame's budget.
void SrcTraceYoung()
{
    const uint i = SrcIndex();
    const uint count = min(SWSweepRW.Load(SRC_YOUNG_COUNT_OFF), SRC_YOUNG_MAX);
    if (i >= count * SRC_YOUNG_RAYS) return;
    const uint packed = SWSweepRW.Load(SrcYoungOff() + (i / SRC_YOUNG_RAYS) * 4u);
    SrcTraceFrom(uint2(packed & 0xFFFFu, packed >> 16), SrcFrame(), i % SRC_YOUNG_RAYS, true);
}

void SrcTraceFrom(uint2 px, uint frame, uint k, bool young)
{
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    uint w, h;
    GBufferB.GetDimensions(w, h);
    if (px.x >= w || px.y >= h) return;
    const float4 wp = GBufferB.Load(px);
    if (wp.w < 0.f) return;
    const float3 n = normalize(GBufferC.Load(px).xyz);
    uint rnd = SrcHash(px.x * 1973u + px.y * 9277u) ^ SrcHash(frame * 26699u + k * 7919u);

    // (the finest voxel level whose window holds the ray's start, off the surface by 1.5 of its voxels)
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    uint level = numLevels;
    float3 origin = wp.xyz;
    for (uint l = 0u; l < numLevels; l++)
    {
        const int4 header = SWVLevelHeader(l);
        const float size = asfloat(header.w);
        const float3 o = wp.xyz + n * (1.5f * size);
        const float3 v = o / size - float3(header.xyz);
        if (all(v >= 2.f) && all(v < 126.f)) { level = l; origin = o; break; }
    }
    if (level >= numLevels) return;

#if SRC_COHERENT
    float3 D;
    if (young)
    {
        // (uniform over the hemisphere)
        const float z = SrcRand(rnd), phi = 2.f * PI * SrcRand(rnd), r = sqrt(saturate(1.f - z * z));
        const float3 tangent = normalize(abs(n.y) < 0.99f ? cross(n, float3(0.f, 1.f, 0.f)) : cross(n, float3(1.f, 0.f, 0.f)));
        D = normalize(tangent * (r * cos(phi)) + cross(n, tangent) * (r * sin(phi)) + n * z);
    }
    else
    {
        D = SrcSharedDirection(k, frame);
        if (dot(D, n) < 0.f) D -= 2.f * dot(D, n) * n;
        D = normalize(D);
    }
#else
    // (uniform over the hemisphere: a pixel's R2 point, moved on each frame)
    const float2 u = frac(float2(SrcHash(px.x * 7919u + px.y * 104729u) >> 8, SrcHash(px.y * 7919u + px.x * 15485863u) >> 8) * (1.f / 16777216.f)
                    + float(frame) * float2(0.7548776662f, 0.5698402910f));
    const float3 tangent = normalize(abs(n.y) < 0.99f ? cross(n, float3(0.f, 1.f, 0.f)) : cross(n, float3(1.f, 0.f, 0.f)));
    const float3 bitangent = cross(n, tangent);
    const float z = u.x, r = sqrt(saturate(1.f - z * z)), phi = 2.f * PI * u.y;
    const float3 D = normalize(tangent * (r * cos(phi)) + bitangent * (r * sin(phi)) + n * z);
#endif

    const float lodF = SrcLodF(wp.xyz);
    const uint lod = min(uint(lodF) + (SrcRand(rnd) < frac(lodF) ? 1u : 0u), SRC_LODS - 1u);

    // (SRC_BUDGET r: the ray's last cascade J, P(J >= j) = r^-j, as the paper's fixed budget a probe: a cascade j probe
    // covers 4^j times the pixels of a cascade 0 one, so a ray reaches it with odds 4^-j, unbiased (it is traced only so far)
    uint lastJ = SRC_NC - 1u;
#if SRC_BUDGET > 0
    {
        const float ub = SrcRand(rnd);
        lastJ = 0u;
        float odds = 1.f / float(SRC_BUDGET);
        while (lastJ + 1u < SRC_NC && ub < odds) { lastJ++; odds *= 1.f / float(SRC_BUDGET); }
    }
#endif
    const float tEnd = (lastJ + 1u == SRC_NC) ? 1e4f : SrcIntervalStart(lod, lastJ + 1u);

    // (traced an interval at a time, cascade j's at the voxel level SRC_SEG_LEVEL j steps coarser than the start's:
    // an interval needs no finer voxels than its probes' spacing; SRC_SEG_LEVEL 0, the whole ray at the start's)
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = D;
    PackedPayload packedPayload = (PackedPayload)0;
    packedPayload.hitT = -1.f;
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
#if SRC_SEG_LEVEL
    for (uint seg = 0u; seg <= lastJ; seg++)
    {
        ray.TMin = SrcIntervalStart(lod, seg);
        ray.TMax = (seg + 1u == SRC_NC) ? 1e4f : SrcIntervalStart(lod, seg + 1u);  // (seg <= lastJ: tEnd at most)
        g_SWVoxelFirstLevel = min(level + max(int(seg) - int(SRC_SEG_SKIP), 0) * SRC_SEG_LEVEL, numLevels - 1u);
        packedPayload = (PackedPayload)0;
        TraceRay(SceneTLAS, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, packedPayload);
        if (packedPayload.hitT >= 0.f) break;
    }
#else
    ray.TMin = 0.f;
    ray.TMax = (SRC_PROFILE & 4) ? min(tEnd, 10.f) : tEnd;
    g_SWVoxelFirstLevel = level;
    TraceRay(SceneTLAS, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, packedPayload);
#endif

    float tHit = 1e30f;
    float3 L = GetGlobalConst(app, skyRadiance);
    if (packedPayload.hitT >= 0.f && (SRC_PROFILE & 2)) tHit = packedPayload.hitT;
    else if (packedPayload.hitT >= 0.f)
    {
        const Payload payload = UnpackPayload(packedPayload);
        tHit = payload.hitT;
        if (payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE) L = 0.f;
        else
        {
            const float lightRandom = SrcRand(rnd);
        #if defined(SW_PROFILE) && (SW_PROFILE & 1)
            const float3 diffuse = 0.f; // (timing only: no direct light, no shadow rays)
        #else
            const float3 diffuse = ProbeDirectLighting(payload, SceneTLAS, GetLights(), lightRandom);
        #endif
            float3 irradiance = 0.f;
        #if SRC_BOUNCE
        #if SRC_BOUNCE == 2
            irradiance = SrcIrradianceRobust(payload.worldPosition, payload.normal);
        #else
            irradiance = SrcIrradianceNearest(payload.worldPosition, payload.normal);
        #endif
        #endif
            L = diffuse + (min(payload.albedo, 0.9f) / PI) * irradiance + payload.emissive;
        }
    }
    L = clamp(L, 0.f, SRC_CLAMP);
    if (any(!isfinite(L))) L = 0.f;

    const uint nb = SRC_WORLD ? 6u : SrcNormalAxis(n);
    const uint3 rgb = uint3(L * 4096.f + 0.5f);
    // (lanes that add to the same probe, then the same bin, do it once between them: one insert, one set of atomics)
    bool going = (SRC_PROFILE & 1) == 0;
    for (uint j = 0u; j < SRC_NC; j++)
    {
        going = going && j <= lastJ && tHit >= SrcIntervalStart(lod, j);
        const bool hit = (j + 1u == SRC_NC) || tHit < SrcIntervalStart(lod, j + 1u);
        const float3 g = wp.xyz / SrcSpacing(lod, j);
        const int3 cell = int3(floor(g));
        const float3 f = g - float3(cell);
        const int3 corner = cell + int3(SrcRand(rnd) < f.x, SrcRand(rnd) < f.y, SrcRand(rnd) < f.z);
        const uint2 key = SrcKey(corner, lod, SrcNb(nb, j));
        uint slot = 0xFFFFFFFFu;
#if !SRC_AGG
        if (going) slot = SrcInsert(j, key, frame);
        bool todo = false;
#else
        bool todo = going;
#endif
        [loop] while (WaveActiveAnyTrue(todo))
        {
            if (todo)
            {
                const uint2 lead = uint2(WaveReadLaneFirst(key.x), WaveReadLaneFirst(key.y));
                if (all(key == lead))
                {
                    uint s = 0xFFFFFFFFu;
                    if (WaveIsFirstLane()) s = SrcInsert(j, key, frame);
                    slot = WaveReadLaneFirst(s);
                    todo = false;
                }
            }
        }
        uint previous;
        if (going && slot == 0xFFFFFFFFu) SWSweepRW.InterlockedAdd(SRC_STATS_OFF, 1u, previous);
        const uint2 bc = SrcDirCoords(D, j), cc = SrcDirCoords(D, j + 1u);
        const uint bin = bc.y * (8u << j) + bc.x;
        const uint child = ((cc.y & 1u) << 1) | (cc.x & 1u);
        const uint at = SrcAccOff(j) + (slot * SrcB(j) + bin) * SRC_ACC_BYTES;
        const uint inc = 1u << (8u * child);
        todo = going && slot != 0xFFFFFFFFu;
#if SRC_PLANE
        if (j == 0u && todo)
        {
            // (where along its normal axis the sample came from, about the probe: its plane)
            const uint axis = min(SrcNb(nb, 0u) >> 1, 2u);
            const float d = clamp(g[axis] - float(corner[axis]), -1.f, 1.f);
            const uint pat = SrcPlaneOff() + slot * SRC_PLANE_BYTES;
            SWSweepRW.InterlockedAdd(pat, uint(int(d * 1024.f)), previous);
            SWSweepRW.InterlockedAdd(pat + 4u, uint(d * d * 1024.f), previous);
            SWSweepRW.InterlockedAdd(pat + 8u, 1u, previous);
        }
#endif
#if !SRC_AGG
        if (todo)
        {
            SWSweepRW.InterlockedAdd(at, inc, previous);
            if (hit)
            {
                if (rgb.r != 0u) SWSweepRW.InterlockedAdd(at + 8u, rgb.r, previous);
                if (rgb.g != 0u) SWSweepRW.InterlockedAdd(at + 12u, rgb.g, previous);
                if (rgb.b != 0u) SWSweepRW.InterlockedAdd(at + 16u, rgb.b, previous);
            }
            else SWSweepRW.InterlockedAdd(at + 4u, inc, previous);
            todo = false;
        }
#endif
        [loop] while (WaveActiveAnyTrue(todo))
        {
            if (todo)
            {
                if (at == WaveReadLaneFirst(at))
                {
                    const uint all = WaveActiveSum(inc), pass = WaveActiveSum(hit ? 0u : inc);
                    const uint3 sum = WaveActiveSum(hit ? rgb : uint3(0u, 0u, 0u));
                    if (WaveIsFirstLane())
                    {
                        SWSweepRW.InterlockedAdd(at, all, previous);
                        if (pass != 0u) SWSweepRW.InterlockedAdd(at + 4u, pass, previous);
                        if (sum.r != 0u) SWSweepRW.InterlockedAdd(at + 8u, sum.r, previous);
                        if (sum.g != 0u) SWSweepRW.InterlockedAdd(at + 12u, sum.g, previous);
                        if (sum.b != 0u) SWSweepRW.InterlockedAdd(at + 16u, sum.b, previous);
                    }
                    todo = false;
                }
            }
        }
        going = going && !hit;
    }
}

#if SRC_WORLD
// (world) One ray of probe slot (cascade j, LOD lod, at q) in bin `bin`: its interval traced, the sample added to the bin
void SrcWorldRay(uint slot, float3 q, uint lod, uint j, uint bin, uint frame)
{
    // (the frame's direction in the bin, the same for every probe: parallel rays from neighbouring probes)
    const uint P = 8u << j, Z = 4u << j;
    // (SRC_WJITTER: 0 the bin's centre, 1 random, n a cycle of n fixed points (a static scene's samples then repeat: no noise))
    const uint seed = SRC_WJITTER == 1u ? frame : (SRC_WJITTER == 0u ? 0u : (frame / SRC_WFRAC) % max(SRC_WJITTER, 1u));
    uint rnd = SrcHash(seed * 26699u + bin * 7919u + j * 104729u + lod * 15485863u + (SRC_WDECOR ? SrcHash(slot * 2654435761u) : 0u));
    const float2 u = SRC_WJITTER == 0u ? float2(0.5f, 0.5f) : float2(SrcRand(rnd), SrcRand(rnd));
    const float y = (float(bin / P) + u.x) * (2.f / float(Z)) - 1.f;
    const float phi = ((float(bin % P) + u.y) / float(P) - 0.5f) * 2.f * PI;
    const float r = sqrt(saturate(1.f - y * y));
    const float3 D = float3(r * cos(phi), y, r * sin(phi));
    const float t0 = SrcIntervalStart(lod, j), t1 = (j + 1u == SRC_NC) ? 1e4f : SrcIntervalStart(lod, j + 1u);
    const float3 origin = q + D * t0;

    // (the finest voxel level whose window holds the interval's start)
    const uint numLevels = min(SWV_LOAD(128u), SWV_MAX_LEVELS);
    uint level = numLevels;
    for (uint l = 0u; l < numLevels; l++)
    {
        const int4 header = SWVLevelHeader(l);
        const float3 v = origin / asfloat(header.w) - float3(header.xyz);
        if (all(v >= 2.f) && all(v < 126.f)) { level = l; break; }
    }
    if (level >= numLevels) return;

    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = D;
    ray.TMin = 0.f;
    ray.TMax = t1 - t0;
    PackedPayload packedPayload = (PackedPayload)0;
    packedPayload.hitT = -1.f;
    RaytracingAccelerationStructure SceneTLAS = GetAccelerationStructure(SCENE_TLAS_INDEX);
    g_SWVoxelFirstLevel = level;
    TraceRay(SceneTLAS, RAY_FLAG_NONE, 0xFF, 0, 0, 0, ray, packedPayload);

    const bool hit = packedPayload.hitT >= 0.f;
    bool back = false;
    float tHit = t1 - t0;
    float3 L = 0.f;
    if (hit)
    {
        const Payload payload = UnpackPayload(packedPayload);
        tHit = payload.hitT;
        back = payload.hitKind == HIT_KIND_TRIANGLE_BACK_FACE;
        if (!back)
        {
            const float3 diffuse = ProbeDirectLighting(payload, SceneTLAS, GetLights(), SRC_WLIGHT_FIXED ? 0.5f : SrcRand(rnd));
            float3 irradiance = 0.f;
        #if SRC_BOUNCE
            irradiance = SrcIrradianceRobust(payload.worldPosition, payload.normal);
        #endif
            L = diffuse + (min(payload.albedo, 0.9f) / PI) * irradiance + payload.emissive;
        }
    }
    else if (j + 1u == SRC_NC) L = GetGlobalConst(app, skyRadiance);
    L = clamp(L, 0.f, SRC_CLAMP);
    if (any(!isfinite(L))) L = 0.f;
    const bool stops = hit || (j + 1u == SRC_NC);

    const uint2 cc = SrcDirCoords(D, j + 1u);
    const uint inc = 1u << (8u * (((cc.y & 1u) << 1) | (cc.x & 1u)));
    const uint at = SrcAccOff(j) + (slot * SrcB(j) + bin) * SRC_ACC_BYTES;
    uint previous;
    SWSweepRW.InterlockedAdd(at, inc, previous);
    if (stops)
    {
        const uint3 rgb = uint3(L * 4096.f + 0.5f);
        if (rgb.r != 0u) SWSweepRW.InterlockedAdd(at + 8u, rgb.r, previous);
        if (rgb.g != 0u) SWSweepRW.InterlockedAdd(at + 12u, rgb.g, previous);
        if (rgb.b != 0u) SWSweepRW.InterlockedAdd(at + 16u, rgb.b, previous);
    }
    else SWSweepRW.InterlockedAdd(at + 4u, inc, previous);
    if (j == 0u)
    {
        // (cascade 0: the hit distance (in spacings: its visibility) and whether it hit a back face (inside geometry))
        SWSweepRW.InterlockedAdd(at + 20u, uint(min(tHit, t1) / SrcSpacing(lod, 0u) * 256.f + 0.5f), previous);
        const uint pat = SrcPlaneOff() + slot * SRC_PLANE_BYTES;
        if (back) SWSweepRW.InterlockedAdd(pat, 1u, previous);
        SWSweepRW.InterlockedAdd(pat + 4u, 1u, previous);
    #if SRC_WRELOC
        if (hit) SWSweepRW.InterlockedMin(pat + (back ? 12u : 8u), (min(uint(tHit / SrcSpacing(lod, 0u) * 1024.f), 0x3FFFFFFu) << 6) | bin, previous);
    #endif
    }
}

// (world) Every probe of every LOD's cascades, made if need be (scrolled in), and its rays: a thread a (probe, bin of the
// frame's share); the threads by LOD, cascade, bin, then probe (x fastest), so that a wave is a row of probes in one
// direction. A new probe traces all its bins at once.
void SrcTraceWorld()
{
    uint i = SrcIndex();
    const uint frame = SrcFrame();
    uint lod = SRC_LODS, j = 0u, cells = 0u;
    uint3 dims = 0u;
    [loop] for (uint l = 0u; l < SRC_LODS && lod == SRC_LODS; l++)
    {
        [loop] for (uint c = 0u; c < SRC_NC; c++)
        {
            const uint3 d = SrcWorldDims(c);
            const uint n = d.x * d.y * d.z * (SrcB(c) / SRC_WFRAC);
            if (i < n) { lod = l; j = c; dims = d; cells = d.x * d.y * d.z; break; }
            i -= n;
        }
    }
    if (lod >= SRC_LODS) return;
    const uint group = i / cells, c = i % cells;
    int3 lo, hi;
    SrcWorldRegion(lod, j, lo, hi);
    const int3 cell = lo + int3(c % dims.x, (c / dims.x) % dims.y, c / (dims.x * dims.y));
    if (any(cell >= hi)) return;
    const uint slot = SrcInsert(j, SrcKey(cell, lod, 6u), frame);
    uint previous;
    if (slot == 0xFFFFFFFFu) { SWSweepRW.InterlockedAdd(SRC_STATS_OFF, 1u, previous); return; }
    const uint born = SWSweepRW.Load(SrcSlotOff(j) + slot * SRC_SLOT_BYTES + 12u);
    float3 q = float3(cell) * SrcSpacing(lod, j) + SRC_WORLD_OFFSET(lod);
#if SRC_WRELOC
    if (j == 0u) q += SrcWorldOffsetOf(SrcPlaneOff() + slot * SRC_PLANE_BYTES) * SrcSpacing(lod, 0u);
#endif
    if (born + SRC_WNEW > frame)
    {
        [loop] for (uint k = 0u; k < SRC_WFRAC; k++) SrcWorldRay(slot, q, lod, j, group * SRC_WFRAC + k, frame);
    }
    else SrcWorldRay(slot, q, lod, j, group * SRC_WFRAC + frame % SRC_WFRAC, frame);
}
#else
void SrcTraceWorld() {}
#endif

// Each bin's samples into its history (a probe born this frame starts again; one not sampled for SRC_ALIVE frames dies)
void SrcResolve()
{
    const uint frame = SrcFrame();
#if SRC_LISTS
    // (cascade j: the root constants' volume index; a thread a bin of a listed probe)
    const uint j = GetDDGIVolumeIndex();
    const uint li = SrcIndex() / SrcB(j), bin = SrcIndex() % SrcB(j);
    if (j >= SRC_NC || li >= SWSweepRW.Load(SRC_COUNT_OFF + 4u * j)) return;
    const uint slot = SWSweepRW.Load(SrcListOff(j) + li * 4u);
    const uint k = slot * SrcB(j) + bin;
    const uint4 info = SWSweepRW.Load4(SrcSlotOff(j) + slot * SRC_SLOT_BYTES);
#endif
#if SRC_LISTS && SRC_FUSE_LINKS
    // (its links too, the next cascade's 8 probes about it: one a lane, lanes 0 to 7)
    if (j + 1u < SRC_NC && bin < 8u)
    {
        const int3 cell = SrcKeyCell(info.xy), odd = cell & 1;
        const int3 o = int3(bin & 1u, (bin >> 1) & 1u, bin >> 2);
        const uint link = any(o > odd) ? 0xFFFFFFFFu : SrcFind(j + 1u, SrcKey((cell >> 1) + o, SrcKeyLod(info.xy), SrcNb(SrcKeyNb(info.xy), j + 1u)));
        SWSweepRW.Store(SrcLinkOff(j) + slot * SRC_LINK_BYTES + 4u * bin, link);
    }
#endif
#if SRC_LISTS && SRC_PLANE
    // (a cascade 0 probe's plane: this frame's samples' mean offset along its normal axis and mean square, into
    // running ones; born, from them alone)
    if (j == 0u && bin == 0u)
    {
        const uint pat = SrcPlaneOff() + slot * SRC_PLANE_BYTES;
        const uint4 pl = SWSweepRW.Load4(pat);
        if (pl.z > 0u || info.w == frame)
        {
            float2 ms = float2(f16tof32(pl.w), f16tof32(pl.w >> 16));
            if (pl.z > 0u)
            {
                const float2 now = float2(float(int(pl.x)), float(pl.y)) / (1024.f * float(pl.z));
                ms = (info.w == frame) ? now : lerp(ms, now, saturate(float(pl.z) / 16.f));
            }
            else ms = float2(0.f, 1.f);  // (born unsampled: anywhere)
            SWSweepRW.Store4(pat, uint4(0u, 0u, 0u, f32tof16(ms.x) | (f32tof16(ms.y) << 16)));
        }
    }
#endif
#if SRC_LISTS && SRC_WORLD
    // (world, a cascade 0 probe: the share of its rays that hit back faces, into a running one (inside geometry))
    if (j == 0u && bin == 0u)
    {
        const uint pat = SrcPlaneOff() + slot * SRC_PLANE_BYTES;
        const uint4 pl = SWSweepRW.Load4(pat);
        if (pl.y > 0u || info.w == frame)
        {
            const bool born = info.w == frame;
            const float now = pl.y > 0u ? float(pl.x) / float(pl.y) : 0.f;
            const float f = born ? now : lerp(f16tof32(SWSweepRW.Load(pat + 16u)), now, saturate(float(pl.y) / float(SRC_WBACK_N)));
            float3 off = born ? 0.f : SrcWorldOffsetOf(pat);
        #if SRC_WRELOC
            // (relocation, in spacings, from this frame's closest hits (DDGI's rules): inside geometry, out through the
            // closest back face; too near a surface, away from it; SRC_WRELOC 2, in the open, towards the nearest surface,
            // a little a frame, to 0.3 spacings from it (the near field: a floor's probes low enough to see what is on it))
            if (!born)
            {
                if (f > SRC_WBACK && pl.w != 0xFFFFFFFFu) off += SrcBinDir(pl.w & 63u, 0u) * (float(pl.w >> 6) / 1024.f + 0.1f);
                else if (pl.z != 0xFFFFFFFFu)
                {
                    const float d = float(pl.z >> 6) / 1024.f;
                    const float3 dir = SrcBinDir(pl.z & 63u, 0u);
                    if (d < 0.2f) off -= dir * (0.2f - d);
                    else if (SRC_WRELOC == 2 && d > 0.3f) off += dir * min(d - 0.3f, 0.05f);
                }
                off = clamp(off, -0.45f, 0.45f);
            }
        #endif
            SWSweepRW.Store4(pat, uint4(0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu));
            SWSweepRW.Store3(pat + 16u, uint3(f32tof16(f), f32tof16(off.x) | (f32tof16(off.y) << 16), f32tof16(off.z)));
        }
    }
#endif
#if !SRC_LISTS
    const uint i = SrcIndex();
    if (i >= SRC_NC * SRC_NB) return;
    const uint j = i / SRC_NB, k = i % SRC_NB;
    const uint slot = k / SrcB(j), bin = k % SrcB(j);
    const uint slotAt = SrcSlotOff(j) + slot * SRC_SLOT_BYTES;
    const uint4 info = SWSweepRW.Load4(slotAt);
    if (!SrcKeyLive(info.xy)) return;
    if (info.z + SRC_ALIVE < frame)
    {
        if (bin == 0u) SWSweepRW.Store2(slotAt, uint2(SRC_TOMB, SRC_TOMB));
        return;
    }
    uint previous;
    if (bin == 0u) SWSweepRW.InterlockedAdd(SRC_STATS_OFF + 4u * (1u + j), 1u, previous);
#endif
    const uint histAt = SrcHistOff(j) + k * SRC_HIST_BYTES, accAt = SrcAccOff(j) + k * SRC_ACC_BYTES;
    uint4 hist = SWSweepRW.Load4(histAt);
    if (info.w == frame)
    {
        hist = uint4(0u, 0u, 0xFFFFFFFFu, 0u);  // (born: no hit radiance, every child passes, no samples)
    #if SRC_WARM > 0
        // (or, warm: the next coarser LOD's probe here, its bins the same directions, its counts capped at SRC_WARM)
        const uint2 key = info.xy;
        const uint lod = SrcKeyLod(key);
        if (lod + 1u < SRC_LODS)
        {
            const uint parent = SrcFind(j, SrcKey(SrcKeyCell(key) >> 1, lod + 1u, SrcKeyNb(key)));
            if (parent != 0xFFFFFFFFu)
            {
                hist = SWSweepRW.Load4(SrcHistOff(j) + (parent * SrcB(j) + bin) * SRC_HIST_BYTES);
                const uint4 n = uint4(hist.w & 255u, (hist.w >> 8) & 255u, (hist.w >> 16) & 255u, hist.w >> 24);
                const uint4 m = min(n, SRC_WARM);
                hist.w = m.x | (m.y << 8) | (m.z << 16) | (m.w << 24);
            #if SRC_WORLD
                hist.y = (hist.y & 0xFFFFu) | (f32tof16(min(f16tof32(hist.y >> 16) * 2.f, SRC_L0)) << 16);  // (its mean hit distance in this LOD's spacings)
            #endif
            }
        }
    #endif
    }
#if SRC_DECAY > 0
    // (the counts decay a quarter every SRC_DECAY frames, floor 3: history in frames, not samples, so that rarely
    // sampled bins still forget, e.g. a light that has moved)
    bool decayed = false;
    if ((frame + slot) % SRC_DECAY == 0u)
    {
        uint4 n = uint4(hist.w & 255u, (hist.w >> 8) & 255u, (hist.w >> 16) & 255u, hist.w >> 24);
        n -= (n + 3u * SRC_DECAY_CEIL) / 4u;
        decayed = (n.x | (n.y << 8) | (n.z << 16) | (n.w << 24)) != hist.w;
        hist.w = n.x | (n.y << 8) | (n.z << 16) | (n.w << 24);
    }
#else
    const bool decayed = false;
#endif
    const uint all = SWSweepRW.Load(accAt);
    if (all == 0u)
    {
        if (info.w == frame || decayed) SWSweepRW.Store4(histAt, hist);
        return;
    }
    const uint pass = SWSweepRW.Load(accAt + 4u);
    const uint3 rgb = SWSweepRW.Load3(accAt + 8u);
    SWSweepRW.Store4(accAt, uint4(0u, 0u, 0u, 0u));
    SWSweepRW.Store(accAt + 16u, 0u);
#if SRC_WORLD
    const uint dsum = SWSweepRW.Load(accAt + 20u);
    SWSweepRW.Store(accAt + 20u, 0u);
    const uint nAll0 = (hist.w & 255u) + ((hist.w >> 8) & 255u) + ((hist.w >> 16) & 255u) + (hist.w >> 24);
    const uint aAll = (all & 255u) + ((all >> 8) & 255u) + ((all >> 16) & 255u) + (all >> 24);
#endif

    uint T = 0u, N = 0u, hits = 0u;
    float histHits = 0.f;
    [unroll] for (uint c = 0u; c < 4u; c++)
    {
        const uint a = (all >> (8u * c)) & 255u, p = (pass >> (8u * c)) & 255u;
        const uint n0 = (hist.w >> (8u * c)) & 255u;
        float t = float((hist.z >> (8u * c)) & 255u) / 255.f;
        histHits += float(n0) * (1.f - t);
        uint n1 = n0;
        if (a > 0u)
        {
            n1 = min(n0 + a, SRC_NMAX);
            t = lerp(t, float(p) / float(a), float(a) / float(n0 > 0u ? max(n1, a + SRC_WCAP) : n1));
            hits += a - p;
        }
        T |= uint(saturate(t) * 255.f + 0.5f) << (8u * c);
        N |= n1 << (8u * c);
    }
    float3 Lhit = float3(f16tof32(hist.x), f16tof32(hist.x >> 16), f16tof32(hist.y));
    if (hits > 0u)
    {
        const float h0 = histHits > 0.f ? max(min(histHits, float(SRC_NMAX)), float(SRC_WCAP)) : 0.f;
        Lhit = lerp(Lhit, float3(rgb) / (4096.f * float(hits)), float(hits) / (h0 + float(hits)));
    }
    hist = uint4(f32tof16(Lhit.r) | (f32tof16(Lhit.g) << 16), f32tof16(Lhit.b), T, N);
#if SRC_WORLD
    // (cascade 0: the bin's mean hit distance, in spacings, for the gather's visibility)
    float mean = f16tof32(hist.y >> 16);
    if (j == 0u)
    {
        const float now = float(dsum) / (256.f * float(aAll));
        mean = nAll0 > 0u ? lerp(mean, now, float(aAll) / float(max(min(nAll0 + aAll, 4u * SRC_NMAX), aAll + SRC_WCAP))) : now;
    }
    hist.y = f32tof16(Lhit.b) | (f32tof16(mean) << 16);
#endif
    SWSweepRW.Store4(histAt, hist);
}

// Each live probe of cascade j < NC-1: the next cascade's 8 probes about it (its grid point halved: on an even
// coordinate the one there, on an odd one the two either side)
void SrcLinks()
{
#if SRC_LISTS
    const uint j = GetDDGIVolumeIndex();
    if (j + 1u >= SRC_NC || SrcIndex() >= SWSweepRW.Load(SRC_COUNT_OFF + 4u * j)) return;
    const uint i = SWSweepRW.Load(SrcListOff(j) + SrcIndex() * 4u);
#else
    uint i = SrcIndex();
    uint j = 0u;
    for (; j + 1u < SRC_NC; j++) { if (i < SrcH(j)) break; i -= SrcH(j); }
    if (j + 1u >= SRC_NC) return;
#endif
    const uint2 key = SWSweepRW.Load2(SrcSlotOff(j) + i * SRC_SLOT_BYTES);
    if (!SrcKeyLive(key)) return;
    const int3 cell = SrcKeyCell(key);
    const uint lod = SrcKeyLod(key), nb = SrcKeyNb(key);
    const int3 base = cell >> 1;
    const int3 odd = cell & 1;
    uint links[8];
    [unroll] for (uint c = 0u; c < 8u; c++)
    {
        const int3 o = int3(c & 1u, (c >> 1) & 1u, c >> 2);
        links[c] = (any(o > odd)) ? 0xFFFFFFFFu : SrcFind(j + 1u, SrcKey(base + o, lod, SrcNb(nb, j + 1u)));
    }
    const uint at = SrcLinkOff(j) + i * SRC_LINK_BYTES;
    SWSweepRW.Store4(at, uint4(links[0], links[1], links[2], links[3]));
    SWSweepRW.Store4(at + 16u, uint4(links[4], links[5], links[6], links[7]));
}

// Cascade j's merged radiance (j: the root constants' volume index; run from the coarsest down)
void SrcMerge()
{
    const uint j = GetDDGIVolumeIndex();
#if SRC_LISTS
    const uint li = SrcIndex() / SrcB(j), bin = SrcIndex() % SrcB(j);
    if (j >= SRC_NC || li >= SWSweepRW.Load(SRC_COUNT_OFF + 4u * j)) return;
    const uint slot = SWSweepRW.Load(SrcListOff(j) + li * 4u);
    const uint k = slot * SrcB(j) + bin;
#else
    const uint k = SrcIndex();
    if (j >= SRC_NC || k >= SRC_NB) return;
    const uint slot = k / SrcB(j), bin = k % SrcB(j);
#endif
    const uint2 key = SWSweepRW.Load2(SrcSlotOff(j) + slot * SRC_SLOT_BYTES);
    if (!SrcKeyLive(key)) return;
    const uint4 hist = SWSweepRW.Load4(SrcHistOff(j) + k * SRC_HIST_BYTES);
    const float3 Lhit = float3(f16tof32(hist.x), f16tof32(hist.x >> 16), f16tof32(hist.y));
    const float3 sky = GetGlobalConst(app, skyRadiance);

    // (children never sampled: their sampled siblings' mean transmittance; none sampled, they pass)
    float tSum = 0.f, nSampled = 0.f;
    [unroll] for (uint c = 0u; c < 4u; c++)
        if (((hist.w >> (8u * c)) & 255u) > 0u) { tSum += float((hist.z >> (8u * c)) & 255u) / 255.f; nSampled += 1.f; }
    const float tFill = nSampled > 0.f ? tSum / nSampled : 1.f;

    uint links[8];
    float wl[8];
    const bool last = (j + 1u == SRC_NC);
    if (!last)
    {
        const uint at = SrcLinkOff(j) + slot * SRC_LINK_BYTES;
        const uint4 l0 = SWSweepRW.Load4(at), l1 = SWSweepRW.Load4(at + 16u);
        links[0] = l0.x; links[1] = l0.y; links[2] = l0.z; links[3] = l0.w; links[4] = l1.x; links[5] = l1.y; links[6] = l1.z; links[7] = l1.w;
        const int3 odd = SrcKeyCell(key) & 1;
        [unroll] for (uint c = 0u; c < 8u; c++)
        {
            const int3 o = int3(c & 1u, (c >> 1) & 1u, c >> 2);
            wl[c] = (links[c] == 0xFFFFFFFFu || any(o > odd)) ? 0.f : (1.f / float(1u << uint(odd.x + odd.y + odd.z)));
        }
    }
#if SRC_DEBUG
    uint dbgMiss = 0u, dbgAll = 0u;
#endif
    float3 M = 0.f;
    [unroll] for (uint c = 0u; c < 4u; c++)
    {
        const bool sampled = ((hist.w >> (8u * c)) & 255u) > 0u;
        const float t = sampled ? float((hist.z >> (8u * c)) & 255u) / 255.f : tFill;
        float3 beyond = sky;
        if (!last)
        {
            const uint cb = SrcChildBin(bin, j, c);
            float3 sum = 0.f;
            float W = 0.f;
            [unroll] for (uint q = 0u; q < 8u; q++)
            {
                if (wl[q] <= 0.f) continue;
                const uint2 m = SWSweepRW.Load2(SrcMergeOff(j + 1u) + (links[q] * SrcB(j + 1u) + cb) * SRC_MERGE_BYTES);
                const float3 mq = float3(f16tof32(m.x), f16tof32(m.x >> 16), f16tof32(m.y));
                if (mq.r < 0.f) continue;  // (unknown: never sampled)
                sum += wl[q] * mq;
                W += wl[q];
            }
            beyond = W > 0.f ? sum / W : Lhit;
        #if SRC_DEBUG
            dbgMiss += (W > 0.f ? 0u : uint(t * 255.f)); dbgAll += uint(t * 255.f);
        #endif
        }
        M += (1.f - t) * Lhit + t * beyond;
    }
#if SRC_DEBUG
    // (stats 5, 6: transmittance (x255) that found no coarser probe, all of it, summed over the cascades)
    dbgMiss = WaveActiveSum(dbgMiss); dbgAll = WaveActiveSum(dbgAll);
    uint dbgPrev;
    if (WaveIsFirstLane()) { SWSweepRW.InterlockedAdd(SRC_STATS_OFF + 20u, dbgMiss >> 8, dbgPrev); SWSweepRW.InterlockedAdd(SRC_STATS_OFF + 24u, dbgAll >> 8, dbgPrev); }
#endif
    M *= 0.25f;
#if SRC_UNKNOWN
    // (a bin never sampled is unknown, not open: marked (negative), so that finer cascades leave it out rather than
    // seeing through it, to the sky at the last)
    // (filled, where its wave of bins (32 neighbouring directions of the probe) has known ones, with their mean)
    {
        const bool known = nSampled > 0.f;
        const float nKnown = WaveActiveSum(known ? 1.f : 0.f);
        const float3 mean = WaveActiveSum(known ? M : 0.f) / max(nKnown, 1.f);
    #if SRC_FILL_N > 0
        // (blended: a bin's own value in proportion to its samples, up to SRC_FILL_N, so that bins don't pop between theirs and the fill)
        const float nTot = float((hist.w & 255u) + ((hist.w >> 8) & 255u) + ((hist.w >> 16) & 255u) + (hist.w >> 24));
        if (nKnown > 0.f) M = lerp(mean, M, known ? saturate(nTot / float(SRC_FILL_N)) : 0.f);
        else if (!known) M = float3(-1.f, 0.f, 0.f);
    #else
        if (!known) M = nKnown > 0.f ? mean : float3(-1.f, 0.f, 0.f);
    #endif
    }
#endif
    SWSweepRW.Store2(SrcMergeOff(j) + k * SRC_MERGE_BYTES, uint2(f32tof16(M.r) | (f32tof16(M.g) << 16), f32tof16(M.b)));
#if SRC_SH_IN_MERGE
    // (cascade 0: a probe's 32 bins are a wave, its SH made here, SrcSH's)
    if (j == 0u) SrcProbeSH(slot, bin, M, float((hist.w & 255u) + ((hist.w >> 8) & 255u) + ((hist.w >> 16) & 255u) + (hist.w >> 24)));
#endif
}

// Cascade 0's merged radiance per probe as L2 SH (a wave of 32 a probe, a bin a lane), and its weight: how sampled it is
void SrcSH()
{
    const uint k = SrcIndex();
    if (k >= SRC_NB) return;
    const uint slot = k / 32u, bin = k % 32u;
    const uint2 key = SWSweepRW.Load2(SrcSlotOff(0u) + slot * SRC_SLOT_BYTES);
    const bool live = SrcKeyLive(key);
    float3 M = 0.f;
    float n = 0.f;
    if (live)
    {
        const uint2 m = SWSweepRW.Load2(SrcMergeOff(0u) + k * SRC_MERGE_BYTES);
        M = float3(f16tof32(m.x), f16tof32(m.x >> 16), f16tof32(m.y));
        const uint N = SWSweepRW.Load(SrcHistOff(0u) + k * SRC_HIST_BYTES + 12u);
        n = float((N & 255u) + ((N >> 8) & 255u) + ((N >> 16) & 255u) + (N >> 24));
    }
    if (!live) return;
    SrcProbeSH(slot, bin, M, n);
}

void SrcProbeSH(uint slot, uint bin, float3 M, float n)
{
    // (unknown bins: the known bins' mean)
    const bool known = M.r >= 0.f;
    const float nKnown = WaveActiveSum(known ? 1.f : 0.f);
    const float3 mean = WaveActiveSum(known ? M : 0.f) / max(nKnown, 1.f);
    if (!known) M = mean;
    float Y[9];
    SrcSHBasis(SrcBinDir(bin, 0u), Y);
    const float dw = 4.f * PI / 32.f;
    float coef[27];
    [unroll] for (uint q = 0u; q < 9u; q++)
    {
        coef[3u * q] = WaveActiveSum(M.r * Y[q] * dw);
        coef[3u * q + 1u] = WaveActiveSum(M.g * Y[q] * dw);
        coef[3u * q + 2u] = WaveActiveSum(M.b * Y[q] * dw);
    }
    const float total = WaveActiveSum(n);
    if (bin != 0u) return;
    uint w[16];
    [unroll] for (uint q = 0u; q < 13u; q++) w[q] = f32tof16(coef[2u * q]) | (f32tof16(2u * q + 1u < 27u ? coef[2u * q + 1u] : 0.f) << 16);
    w[13] = f32tof16(coef[26]);
    w[14] = 0u;
    // (the weight: a quarter of the bins' children full)
    w[15] = asuint(saturate(total / (32.f * float(SRC_NMAX))));
    const uint at = SrcSHOff() + slot * SRC_SH_BYTES;
    SWSweepRW.Store4(at, uint4(w[0], w[1], w[2], w[3]));
    SWSweepRW.Store4(at + 16u, uint4(w[4], w[5], w[6], w[7]));
    SWSweepRW.Store4(at + 32u, uint4(w[8], w[9], w[10], w[11]));
    SWSweepRW.Store4(at + 48u, uint4(w[12], w[13], w[14], w[15]));
}

// Each pixel's indirect light (as IndirectCS.hlsl writes it): albedo / pi times its irradiance from cascade 0
void SrcGather()
{
    const uint2 px = DispatchRaysIndex().xy;
    if (all(px == 0u)) SWSweepRW.Store(SRC_FRAME_OFF, SWSweepRW.Load(SRC_FRAME_OFF) + 1u);  // (the next frame's)
    if (all(px == 0u)) { SWSweepRW.Store4(SRC_STATS_OFF, uint4(0u, 0u, 0u, 0u)); SWSweepRW.Store4(SRC_STATS_OFF + 16u, uint4(0u, 0u, 0u, 0u)); SWSweepRW.Store4(SRC_COUNT_OFF, uint4(0u, 0u, 0u, 0u)); }
    RWTexture2D<float4> GBufferA = GetRWTex2D(GBUFFERA_INDEX);
    RWTexture2D<float4> GBufferB = GetRWTex2D(GBUFFERB_INDEX);
    RWTexture2D<float4> GBufferC = GetRWTex2D(GBUFFERC_INDEX);
    RWTexture2D<float4> Output = GetRWTex2D(DDGI_OUTPUT_INDEX);
    uint w, h;
    GBufferB.GetDimensions(w, h);
    if (px.x >= w || px.y >= h) return;
    const float4 albedo = GBufferA.Load(px);
    float3 color = 0.f;
    if (albedo.a > 0.f)
    {
        const float4 wp = GBufferB.Load(px);
        const float3 n = normalize(GBufferC.Load(px).xyz);
        const float lodF = SrcLodF(wp.xyz);
        const uint lod0 = uint(lodF);
        const float blend = (lod0 + 1u < SRC_LODS) ? frac(lodF) : 0.f;
    #if SRC_GATHER_SUM
        float3 coef[9];
        [unroll] for (uint q = 0u; q < 9u; q++) coef[q] = 0.f;
        float W = 0.f;
        if (blend < 0.999f) W += SrcAccumulateLod(wp.xyz, n, lod0, 1.f - blend, coef);
        if (blend > 0.001f) W += SrcAccumulateLod(wp.xyz, n, lod0 + 1u, blend, coef);
    #if SRC_WORLD
        // (world: probes about it all inside geometry or unseen: the coarser LODs')
        [loop] for (uint up = lod0 + 1u; up < SRC_LODS && W < 1e-3f; up++) W += SrcAccumulateLod(wp.xyz, n, up, 1.f, coef);
    #endif
        const float3 irradiance = W > 1e-4f ? SrcSHEvaluate(coef, n) / W : 0.f;
        const float Wg = W;
    #else
        float4 E = 0.f;
        if (blend < 0.999f) E += (1.f - blend) * SrcIrradianceLod(wp.xyz, n, lod0);
        if (blend > 0.001f) E += blend * SrcIrradianceLod(wp.xyz, n, lod0 + 1u);
        const float Wg = E.w;
        const float3 irradiance = E.w > 1e-4f ? E.xyz / E.w : 0.f;
    #endif
    #if SRC_YOUNG_MAX > 0
        // (newly seen probes: one pixel a 4 x 4 block, moving on each frame, listed for catch-up rays next frame)
        const uint pick = (SrcHash((px.x >> 2) * 7919u + (px.y >> 2) * 104729u) + SWSweepRW.Load(SRC_FRAME_OFF) * 7u) & 15u;
        const bool young = Wg < SRC_YOUNG_W && ((px.x & 3u) | ((px.y & 3u) << 2)) == pick;
        const uint youngs = WaveActiveCountBits(young);
        uint base = 0u;
        if (youngs > 0u && WaveIsFirstLane()) SWSweepRW.InterlockedAdd(SRC_YOUNG_COUNT_OFF, youngs, base);
        base = WaveReadLaneFirst(base) + WavePrefixCountBits(young);
        if (young && base < SRC_YOUNG_MAX) SWSweepRW.Store(SrcYoungOff() + base * 4u, px.x | (px.y << 16));
    #endif
        color = (SRGBToLinear(albedo.rgb) / PI) * irradiance;
    }
    Output[px] = float4(color, 1.f);
}

// ---[ Live probe lists (SRC_LISTS) ]---
// Each slot: dead (not sampled for SRC_ALIVE frames) made a tombstone, live listed for its cascade
void SrcCompact()
{
    if (SrcIndex() == 0u) SWSweepRW.Store(SRC_YOUNG_COUNT_OFF, 0u);
    uint i = SrcIndex();
    uint j = 0u;
    for (; j < SRC_NC; j++) { if (i < SrcH(j)) break; i -= SrcH(j); }
    if (j >= SRC_NC) return;
    const uint slotAt = SrcSlotOff(j) + i * SRC_SLOT_BYTES;
    const uint4 info = SWSweepRW.Load4(slotAt);
    if (!SrcKeyLive(info.xy)) return;
    if (info.z + SRC_ALIVE < SrcFrame()) { SWSweepRW.Store2(slotAt, uint2(SRC_TOMB, SRC_TOMB)); return; }
    uint at;
    SWSweepRW.InterlockedAdd(SRC_COUNT_OFF + 4u * j, 1u, at);
    SWSweepRW.Store(SrcListOff(j) + at * 4u, i);
}

// The indirect dispatches' sizes from the counts (rows of 2^20 threads, groups of 64), and the counts into the stats
void SrcArgs()
{
    if (SrcIndex() != 0u) return;
    for (uint j = 0u; j < SRC_NC; j++)
    {
        const uint c = SWSweepRW.Load(SRC_COUNT_OFF + 4u * j);
        SWSweepRW.Store(SRC_STATS_OFF + 4u * (1u + j), c);
        const uint n = c * SrcB(j);
        SWSweepRW.Store3(SRC_ARGS_OFF + j * 24u, uint3(n == 0u ? 0u : (min(n, 1u << 20) + 63u) / 64u, (n + (1u << 20) - 1u) >> 20, 1u));
        SWSweepRW.Store3(SRC_ARGS_OFF + j * 24u + 12u, uint3((c + 63u) / 64u, c == 0u ? 0u : 1u, 1u));
    }
}
