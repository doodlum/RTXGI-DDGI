/*
* The software ray tracing kernel (shaders/include/SWKernel.hlsl) ported to CUDA: the same data, the same
* traversal, for a cubin that NVAPI launches on a D3D12 or D3D11 device (docs/GameIntegration.md, 11.1).
*
* Inputs are GPU addresses (Params). Rays: 2 float4s each (origin, tmin; direction, tmax). Hits: a uint4 each
* (t as float bits or ~0u for no hit, cluster triangle, instance, flags: 1 found, 2 front face).
* The alpha test is SWK_ALPHA_MODE 2 (a hit where the baked coverage is a half or more): deterministic, so the
* HLSL kernel's hits can be compared one to one.
*
* Entry points (each a block of SWT_BLOCK threads):
*   SWTraceSimple      a thread per ray
*   SWTracePersistent  persistent warps: each warp takes 32 rays at a time from p.counter (zeroed before)
*/

#include <stdint.h>

#ifndef SWT_BLOCK
#define SWT_BLOCK 64
#endif
#ifndef SWT_STACK
#define SWT_STACK 48
#endif
#define SWT_TOP_STACK 32
#ifndef SWT_SHARED
#define SWT_SHARED 0 // the stack's first entries in shared memory (Ylitie et al.); the rest in local memory
#endif

#define SWK_TRI_OPAQUE       0x80000000u
#define SWK_RECORD_MIRRORED  1u
#define SWK_RECORD_CULLED    2u
#define SWK_RECORD_CELL      4u
#define SWK_RECORD_STALE     8u
#define SWK_TRI_MIRRORED     0x40000000u

struct Params
{
    const float4* top;
    const float4* nodes;
    const float4* tris;
    const uint4*  attr;
    const float4* rays;
    uint4*        hits;
    unsigned*     counter;
    unsigned      rayCount;
    unsigned      anyHit;
};

struct Hit
{
    bool found, front;
    float t, u, v;
    unsigned tri, instance;
};

__device__ __forceinline__ float4 Top4(const Params& p, unsigned i)  { return __ldg(p.top + i); }
__device__ __forceinline__ float4 Node4(const Params& p, unsigned i) { return __ldg(p.nodes + i); }
__device__ __forceinline__ float4 Tri4(const Params& p, unsigned i)  { return __ldg(p.tris + i); }
__device__ __forceinline__ unsigned U(float f) { return __float_as_uint(f); }
__device__ __forceinline__ float F(unsigned u) { return __uint_as_float(u); }
__device__ __forceinline__ unsigned HighBit(unsigned x) { return 31u - __clz(x); }

__device__ __forceinline__ float4 UnpackQ8x4(unsigned w)
{
    const unsigned m = 0x007F8000u, b = 0x3F800000u;
    return make_float4(F(((w << 15) & m) | b), F(((w << 7) & m) | b), F(((w >> 1) & m) | b), F(((w >> 9) & m) | b));
}

__device__ __forceinline__ float C(const float4& v, int i) { return i == 0 ? v.x : i == 1 ? v.y : i == 2 ? v.z : v.w; }

__device__ __forceinline__ unsigned ChildHits(unsigned meta4, unsigned octinv4,
    float4 lox4, float4 hix4, float4 loy4, float4 hiy4, float4 loz4, float4 hiz4,
    float3 idir, float3 orig, float tmin, float tmax)
{
    const unsigned is_inner4 = (meta4 & (meta4 << 1)) & 0x10101010u;
    const unsigned inner_mask4 = (is_inner4 << 4) - (is_inner4 >> 4);
    const unsigned bit_index4 = (meta4 ^ (octinv4 & inner_mask4)) & 0x1F1F1F1Fu;
    const unsigned child_bits4 = (meta4 >> 5) & 0x07070707u;
    unsigned hitmask = 0;
#pragma unroll
    for (int i = 0; i < 4; i++)
    {
        const float t0 = fmaxf(fmaxf(fmaxf(C(lox4, i) * idir.x + orig.x, C(loy4, i) * idir.y + orig.y), C(loz4, i) * idir.z + orig.z), tmin);
        const float t1 = fminf(fminf(fminf(C(hix4, i) * idir.x + orig.x, C(hiy4, i) * idir.y + orig.y), C(hiz4, i) * idir.z + orig.z), tmax);
        if (t0 <= t1) hitmask |= ((child_bits4 >> (i * 8)) & 255u) << ((bit_index4 >> (i * 8)) & 31u);
    }
    return hitmask;
}

__device__ __forceinline__ bool AlphaPass(const Params& p, unsigned tri, float u, float v)
{
    const uint4 c = __ldg(p.attr + tri * 2u); // 32 bytes a cluster triangle: the first 16
    const float coverage = (float(c.x >> 24) * (1.f - u - v) + float(c.y >> 24) * u + float(c.z >> 24) * v) * (1.f / 255.f);
    return coverage >= 0.5f;
}

__device__ __forceinline__ float3 f3(float x, float y, float z) { return make_float3(x, y, z); }
__device__ __forceinline__ float3 sub(float3 a, float3 b) { return f3(a.x - b.x, a.y - b.y, a.z - b.z); }
__device__ __forceinline__ float3 cross3(float3 a, float3 b) { return f3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
__device__ __forceinline__ float dot3(float3 a, float3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
__device__ __forceinline__ float rcpClamp(float d) { return fminf(fmaxf(1.f / d, -1e27f), 1e27f); }

__device__ void TraceBVH(const Params& p, unsigned root, bool perTriangle, unsigned recordInstance, bool recordMirrored, unsigned buildId, unsigned liveBase,
    float3 O, float3 D, float tmin, bool acceptFirst, Hit& hit)
{
    const float3 rD = f3(rcpClamp(D.x), rcpClamp(D.y), rcpClamp(D.z));
#if SWT_SHARED > 0
    __shared__ uint2 sstack[SWT_SHARED * SWT_BLOCK];
    uint2 stack[SWT_STACK - SWT_SHARED > 0 ? SWT_STACK - SWT_SHARED : 1];
#define SWT_PUSH(v) do { if (stackPtr < SWT_SHARED) sstack[stackPtr * SWT_BLOCK + threadIdx.x] = (v); else stack[stackPtr - SWT_SHARED] = (v); stackPtr++; } while (0)
#define SWT_POP() (--stackPtr < SWT_SHARED ? sstack[stackPtr * SWT_BLOCK + threadIdx.x] : stack[stackPtr - SWT_SHARED])
#else
    uint2 stack[SWT_STACK];
#define SWT_PUSH(v) (stack[stackPtr++] = (v))
#define SWT_POP() (stack[--stackPtr])
#endif
    unsigned stackPtr = 0;
    const unsigned octinv4 = (7u - ((D.x < 0 ? 4u : 0u) | (D.y < 0 ? 2u : 0u) | (D.z < 0 ? 1u : 0u))) * 0x1010101u;
    const float3 rDs = f3(rD.x * 256.f, rD.y * 256.f, rD.z * 256.f);
    uint2 ngroup = make_uint2(root, 0x80000000u), tgroup = make_uint2(0, 0);
    bool done = false;
    while (!done)
    {
        const unsigned imask = ngroup.y;
        const unsigned child_bit_index = HighBit(ngroup.y);
        const unsigned child_node_base_index = ngroup.x;
        ngroup.y &= ~(1u << child_bit_index);
        if (ngroup.y > 0x00FFFFFFu && stackPtr < SWT_STACK) SWT_PUSH(ngroup);
        {
            const unsigned slot_index = (child_bit_index - 24) ^ (octinv4 & 255);
            const unsigned relative_index = __popc(imask & ~(0xFFFFFFFFu << slot_index));
            const unsigned a = (child_node_base_index + relative_index) * 5;
            const float4 n0 = Node4(p, a), n1 = Node4(p, a + 1), n2 = Node4(p, a + 2), n3 = Node4(p, a + 3), n4 = Node4(p, a + 4);
            const unsigned e4 = U(n0.w);
            ngroup.x = U(n1.x);
            tgroup = make_uint2(U(n1.y), 0);
            const float3 idir = f3(F((e4 & 255) << 23) * rDs.x, F(((e4 >> 8) & 255) << 23) * rDs.y, F(((e4 >> 16) & 255) << 23) * rDs.z);
            const float3 orig = f3((n0.x - O.x) * rD.x - idir.x, (n0.y - O.y) * rD.y - idir.y, (n0.z - O.z) * rD.z - idir.z);
            unsigned hitmask = ChildHits(U(n1.z), octinv4,
                UnpackQ8x4(U(rD.x < 0 ? n3.z : n2.x)), UnpackQ8x4(U(rD.x < 0 ? n2.x : n3.z)),
                UnpackQ8x4(U(rD.y < 0 ? n4.x : n2.z)), UnpackQ8x4(U(rD.y < 0 ? n2.z : n4.x)),
                UnpackQ8x4(U(rD.z < 0 ? n4.z : n3.x)), UnpackQ8x4(U(rD.z < 0 ? n3.x : n4.z)),
                idir, orig, tmin, hit.t);
            hitmask |= ChildHits(U(n1.w), octinv4,
                UnpackQ8x4(U(rD.x < 0 ? n3.w : n2.y)), UnpackQ8x4(U(rD.x < 0 ? n2.y : n3.w)),
                UnpackQ8x4(U(rD.y < 0 ? n4.y : n2.w)), UnpackQ8x4(U(rD.y < 0 ? n2.w : n4.y)),
                UnpackQ8x4(U(rD.z < 0 ? n4.w : n3.y)), UnpackQ8x4(U(rD.z < 0 ? n3.y : n4.w)),
                idir, orig, tmin, hit.t);
            ngroup.y = (hitmask & 0xFF000000u) | (e4 >> 24);
            tgroup.y = hitmask & 0x00FFFFFFu;
        }
        while (tgroup.y != 0 && !done)
        {
            const unsigned triangleIndex = HighBit(tgroup.y);
            const unsigned triAddr = tgroup.x + triangleIndex * 3;
            tgroup.y -= 1u << triangleIndex;
            const float4 t0 = Tri4(p, triAddr), t1 = Tri4(p, triAddr + 1), t2 = Tri4(p, triAddr + 2);
            const float3 e1 = f3(t0.x, t0.y, t0.z), e2 = f3(t1.x, t1.y, t1.z);
            const float3 r = cross3(D, e1);
            const float det = dot3(e2, r);
            const float f = 1.f / det;
            const float3 s = sub(O, f3(t2.x, t2.y, t2.z));
            const float u = f * dot3(s, r);
            const float3 q = cross3(s, e2);
            const float v = f * dot3(D, q);
            if (u >= 0 && v >= 0 && u + v <= 1)
            {
                const float d = f * dot3(e1, q);
                if (d >= tmin && d < hit.t)
                {
                    const unsigned geometry = U(t1.w), tri = U(t2.w);
                    const unsigned instance = perTriangle ? U(t0.w) : recordInstance;
                    bool accepted = true;
                    if (buildId != 0u)
                    {
                        const float4 live = Top4(p, liveBase + (instance >> 2));
                        accepted = U(C(live, instance & 3u)) == buildId;
                    }
                    if (accepted && (geometry & SWK_TRI_OPAQUE) == 0) accepted = AlphaPass(p, tri, u, v);
                    if (accepted)
                    {
                        const bool mirrored = perTriangle ? ((geometry & SWK_TRI_MIRRORED) != 0) : recordMirrored;
                        hit.found = true;
                        hit.t = d;
                        hit.u = u; hit.v = v;
                        hit.tri = tri;
                        hit.instance = instance;
                        hit.front = (det > 0) != mirrored;
                        if (acceptFirst) done = true;
                    }
                }
            }
        }
        if (!done && ngroup.y <= 0x00FFFFFFu)
        {
            if (stackPtr == 0) done = true;
            else ngroup = SWT_POP();
        }
    }
}

__device__ void TopLeaf(const Params& p, unsigned first, unsigned count, uint4 header, float3 O, float3 D, float tmin, bool acceptFirst, Hit& hit, bool& done)
{
    for (unsigned k = first; k < first + count && !done; k++)
    {
        const unsigned base = header.z + k * 4;
        const float4 infoF = Top4(p, base + 3);
        const uint4 info = make_uint4(U(infoF.x), U(infoF.y), U(infoF.z), U(infoF.w));
        if ((info.z & SWK_RECORD_CULLED) != 0 || info.w == 0xFFFFFFFFu) continue;
        const float4 r0 = Top4(p, base), r1 = Top4(p, base + 1), r2 = Top4(p, base + 2);
        const float3 Oo = f3(r0.x * O.x + r0.y * O.y + r0.z * O.z + r0.w, r1.x * O.x + r1.y * O.y + r1.z * O.z + r1.w, r2.x * O.x + r2.y * O.y + r2.z * O.z + r2.w);
        const float3 Do = f3(r0.x * D.x + r0.y * D.y + r0.z * D.z, r1.x * D.x + r1.y * D.y + r1.z * D.z, r2.x * D.x + r2.y * D.y + r2.z * D.z);
        TraceBVH(p, info.w, (info.z & SWK_RECORD_CELL) != 0, info.y, (info.z & SWK_RECORD_MIRRORED) != 0, (info.z & SWK_RECORD_STALE) != 0 ? info.x : 0u, header.w, Oo, Do, tmin, acceptFirst, hit);
        if (acceptFirst && hit.found) done = true;
    }
}

__device__ Hit Trace(const Params& p, float3 O, float3 D, float tmin, float tmax, bool acceptFirst)
{
    Hit hit;
    hit.found = false; hit.front = true; hit.t = tmax; hit.u = hit.v = 0.f; hit.tri = 0; hit.instance = 0;
    const float4 hF = Top4(p, 0);
    const uint4 header = make_uint4(U(hF.x), U(hF.y), U(hF.z), U(hF.w));
    if (header.y == 0xFFFFFFFFu) return hit;
    const float3 rD = f3(rcpClamp(D.x), rcpClamp(D.y), rcpClamp(D.z));
    unsigned stack[SWT_TOP_STACK];
    unsigned stackPtr = 0;
    stack[stackPtr++] = header.y;
    bool done = false;
    while (stackPtr > 0 && !done)
    {
        const unsigned node = stack[--stackPtr];
        float4 lo = Top4(p, 1 + node * 2), hi = Top4(p, 2 + node * 2);
        {
            const float ax = (lo.x - O.x) * rD.x, bx = (hi.x - O.x) * rD.x;
            const float ay = (lo.y - O.y) * rD.y, by = (hi.y - O.y) * rD.y;
            const float az = (lo.z - O.z) * rD.z, bz = (hi.z - O.z) * rD.z;
            if (fmaxf(fmaxf(fmaxf(fminf(ax, bx), fminf(ay, by)), fminf(az, bz)), tmin) > fminf(fminf(fminf(fmaxf(ax, bx), fmaxf(ay, by)), fmaxf(az, bz)), hit.t)) continue;
        }
        bool leaf = true;
        while (U(hi.w) == 0)
        {
            const unsigned left = U(lo.w);
            const float4 lo0 = Top4(p, 1 + left * 2), hi0 = Top4(p, 2 + left * 2), lo1 = Top4(p, 3 + left * 2), hi1 = Top4(p, 4 + left * 2);
            float tn[2], tf[2];
            {
                const float ax = (lo0.x - O.x) * rD.x, bx = (hi0.x - O.x) * rD.x, ay = (lo0.y - O.y) * rD.y, by = (hi0.y - O.y) * rD.y, az = (lo0.z - O.z) * rD.z, bz = (hi0.z - O.z) * rD.z;
                tn[0] = fmaxf(fmaxf(fmaxf(fminf(ax, bx), fminf(ay, by)), fminf(az, bz)), tmin);
                tf[0] = fminf(fminf(fmaxf(ax, bx), fmaxf(ay, by)), fmaxf(az, bz));
            }
            {
                const float ax = (lo1.x - O.x) * rD.x, bx = (hi1.x - O.x) * rD.x, ay = (lo1.y - O.y) * rD.y, by = (hi1.y - O.y) * rD.y, az = (lo1.z - O.z) * rD.z, bz = (hi1.z - O.z) * rD.z;
                tn[1] = fmaxf(fmaxf(fmaxf(fminf(ax, bx), fminf(ay, by)), fminf(az, bz)), tmin);
                tf[1] = fminf(fminf(fmaxf(ax, bx), fmaxf(ay, by)), fmaxf(az, bz));
            }
            const bool in0 = tn[0] <= fminf(tf[0], hit.t), in1 = tn[1] <= fminf(tf[1], hit.t);
            if (!in0 && !in1) { leaf = false; break; }
            const bool first1 = in1 && (!in0 || tn[1] < tn[0]);
            if (in0 && in1 && stackPtr < SWT_TOP_STACK) stack[stackPtr++] = first1 ? left : left + 1;
            if (first1) { lo = lo1; hi = hi1; } else { lo = lo0; hi = hi0; }
        }
        if (!leaf) continue;
        TopLeaf(p, U(lo.w), U(hi.w), header, O, D, tmin, acceptFirst, hit, done);
    }
    return hit;
}

__device__ __forceinline__ void TraceOne(const Params& p, unsigned i)
{
    const float4 a = __ldg(p.rays + i * 2), b = __ldg(p.rays + i * 2 + 1);
    const Hit h = Trace(p, f3(a.x, a.y, a.z), f3(b.x, b.y, b.z), a.w, b.w, p.anyHit != 0);
    p.hits[i] = make_uint4(h.found ? U(h.t) : 0xFFFFFFFFu, h.tri, h.instance, (h.found ? 1u : 0u) | (h.front ? 2u : 0u));
}

extern "C" __global__ void __launch_bounds__(SWT_BLOCK) SWTraceSimple(Params p)
{
    const unsigned i = blockIdx.x * SWT_BLOCK + threadIdx.x;
    if (i < p.rayCount) TraceOne(p, i);
}

extern "C" __global__ void __launch_bounds__(SWT_BLOCK) SWTracePersistent(Params p)
{
    const unsigned lane = threadIdx.x & 31u;
    for (;;)
    {
        unsigned base = 0;
        if (lane == 0) base = atomicAdd(p.counter, 32u);
        base = __shfl_sync(0xFFFFFFFFu, base, 0);
        if (base >= p.rayCount) return;
        const unsigned i = base + lane;
        if (i < p.rayCount) TraceOne(p, i);
        __syncwarp();
    }
}
