/*
* Software ray tracing for the D3D12 test harness.
*
* A TinyBVH CWBVH8 is built on the CPU over every scene triangle in world space, once at load
* (scene instances are static). Each pass's DXR ray generation shader is also compiled as a compute
* shader (shaders/SoftwareRayGen.hlsl) that walks this tree in place of TraceRay. Graphics::Globals::softwareRT
* picks the path at run time, so the two can be compared on the same frame.
*/

// TinyBVH first: its implementation should not see the Windows headers' macros.
#if defined(_MSC_VER)
// Under MSVC TinyBVH's thread pool includes windows.h from inside namespace tinybvh, which leaves GUID and
// friends in that namespace and breaks every later Windows header. Include it here, at global scope, first.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#pragma warning(push, 0)
#endif
#define TINYBVH_IMPLEMENTATION
#define NO_DOUBLE_PRECISION_SUPPORT
#include "../../../thirdparty/tinybvh/tiny_bvh.h"
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

#include "Graphics.h"
#include "../../../thirdparty/meshoptimizer/src/meshoptimizer.h"

#include <unordered_set>
#include <unordered_map>
#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <future>
#include <vector>

namespace Graphics
{
    namespace D3D12
    {
        // Geometry flags packed with the geometry index; must match shaders/SoftwareRayGen.hlsl
        static const UINT SW_GEOMETRY_OPAQUE = 0x80000000u;
        static const UINT SW_GEOMETRY_MIRRORED = 0x40000000u;

        static bool g_voxelsStale = false;  // the voxel clipmap missed updates (the probe rays traced the triangles)
        static float AsFloat(UINT u) { float f; memcpy(&f, &u, sizeof(f)); return f; }
        static UINT AsUint(float f) { UINT u; memcpy(&u, &f, sizeof(u)); return u; }

        /**
         * Create a device ByteAddressBuffer from CPU data, with its SRV at the given descriptor heap slot.
         * The copy goes on the initialization command list.
         */
        bool CreateRawBuffer(
            Globals& d3d,
            Resources& resources,
            const void* data,
            UINT dataSize,
            UINT heapSlot,
            ID3D12Resource** buffer,
            ID3D12Resource** upload,
            D3D12_RESOURCE_FLAGS flags)
        {
            UINT size = ALIGN(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, dataSize);
            // data null: the buffer alone, its contents left to later copies (no upload buffer)
            BufferDesc desc = { size, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
            if (data && !CreateBuffer(d3d, desc, upload)) return false;
            desc = { size, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, flags };
            if (!CreateBuffer(d3d, desc, buffer)) return false;

            if (data)
            {
                UINT8* ptr = nullptr;
                D3D12_RANGE readRange = {};
                if (FAILED((*upload)->Map(0, &readRange, reinterpret_cast<void**>(&ptr)))) return false;
                memset(ptr, 0, size);
                memcpy(ptr, data, dataSize);
                (*upload)->Unmap(0, nullptr);

                d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(*buffer, 0, *upload, 0, size);
            }

            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = *buffer;
            barrier.Transition.StateBefore = data ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);

            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            srvDesc.Buffer.NumElements = size / 4;
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

            D3D12_CPU_DESCRIPTOR_HANDLE handle;
            handle.ptr = resources.srvDescHeapStart.ptr + (heapSlot * resources.srvDescHeapEntrySize);
            d3d.device->CreateShaderResourceView(*buffer, &srvDesc, handle);
            return true;
        }

        void CreateRawSRV(Globals& d3d, Resources& resources, ID3D12Resource* buffer, UINT heapSlot)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
            srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
            srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srvDesc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            D3D12_RESOURCE_DESC bufferDesc = rtxgi::ResourceDesc(buffer);
            srvDesc.Buffer.NumElements = static_cast<UINT>(bufferDesc.Width / 4);
            srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            D3D12_CPU_DESCRIPTOR_HANDLE handle;
            handle.ptr = resources.srvDescHeapStart.ptr + (heapSlot * resources.srvDescHeapEntrySize);
            d3d.device->CreateShaderResourceView(buffer, &srvDesc, handle);
        }

        static bool CreateSoftwareProxy(Globals& d3d, Resources& resources, const Scenes::Scene& scene, UINT baseSlot, std::ofstream& log);

        // ---[ Moving instances ]---
        // Each mesh a moving instance uses gets a CWBVH8 in its object space, built once (a BLAS); all of them share
        // one node and one triangle buffer, their child and triangle offsets rebased. A top level BVH over the
        // instances' world bounds is rebuilt on the CPU every frame and copied up (UpdateSoftwareInstances): rays
        // walk it after the static BVH, and each instance they enter in its object space.
        static bool CreateSoftwareInstances(Globals& d3d, Resources& resources, const Scenes::Scene& scene, std::ofstream& log)
        {
            resources.swInstMeshRoot.assign(scene.meshes.size(), ~0u);
            resources.swDynamicDraws.clear();
            std::vector<tinybvh::bvhvec4> nodes, tris;
            UINT dynamicCount = 0;
            for (UINT instanceIndex = 0; instanceIndex < static_cast<UINT>(scene.instances.size()); instanceIndex++)
            {
                const Scenes::MeshInstance& instance = scene.instances[instanceIndex];
                if (!instance.dynamic) continue;
                dynamicCount++;
                const Scenes::Mesh& mesh = scene.meshes[instance.meshIndex];
                // RTXGI_RT_ONLY_COPIES (measurement): instances that stay put are traced but not rasterized, so that
                // thousands of draws do not hide the tracing's cost
                static const bool rtOnlyCopies = std::getenv("RTXGI_RT_ONLY_COPIES") != nullptr;
                for (UINT g = 0; g < static_cast<UINT>(mesh.primitives.size()) && !(rtOnlyCopies && instance.motionPeriod <= 0.f); g++)
                    resources.swDynamicDraws.push_back({ instanceIndex, g, static_cast<UINT>(mesh.primitives[g].indices.size() / 3) * 3 });
                if (resources.swInstMeshRoot[instance.meshIndex] != ~0u) continue;

                std::vector<tinybvh::bvhvec4> positions;
                std::vector<UINT> ids;
                for (UINT g = 0; g < static_cast<UINT>(mesh.primitives.size()); g++)
                {
                    const Scenes::MeshPrimitive& primitive = mesh.primitives[g];
                    const UINT geometry = g | (primitive.opaque ? SW_GEOMETRY_OPAQUE : 0);
                    for (size_t i = 0; i + 2 < primitive.indices.size(); i += 3)
                    {
                        for (size_t k = 0; k < 3; k++)
                        {
                            const auto& p = primitive.vertices[primitive.indices[i + k]].position;
                            positions.emplace_back(p.x, p.y, p.z, 0.f);
                        }
                        ids.push_back(0); ids.push_back(geometry); ids.push_back(static_cast<UINT>(i / 3));
                    }
                }
                const UINT numTris = static_cast<UINT>(ids.size() / 3);
                if (numTris == 0) continue;
                tinybvh::BVH8_CWBVH tree;
                tree.Build(positions.data(), numTris);
                const UINT nodeBase = static_cast<UINT>(nodes.size() / 5), triBase = static_cast<UINT>(tris.size());
                for (uint32_t i = 0; i < tree.usedTriBlocks; i += 3)
                {
                    const UINT id = AsUint(tree.bvh8Tris[i + 2].w);
                    tree.bvh8Tris[i + 0].w = AsFloat(ids[id * 3 + 0]);
                    tree.bvh8Tris[i + 1].w = AsFloat(ids[id * 3 + 1]);
                    tree.bvh8Tris[i + 2].w = AsFloat(ids[id * 3 + 2]);
                }
                for (uint32_t n = 0; n + 4 < tree.usedBlocks; n += 5)
                {
                    tinybvh::bvhvec4& n1 = tree.bvh8Data[n + 1];
                    n1.x = AsFloat(AsUint(n1.x) + nodeBase); // child node base, in nodes
                    n1.y = AsFloat(AsUint(n1.y) + triBase);  // triangle base, in float4s
                }
                nodes.insert(nodes.end(), tree.bvh8Data, tree.bvh8Data + tree.usedBlocks);
                tris.insert(tris.end(), tree.bvh8Tris, tree.bvh8Tris + tree.usedTriBlocks);
                resources.swInstMeshRoot[instance.meshIndex] = nodeBase;
                log << "\n  Moving instance BLAS for mesh " << instance.meshIndex << ": " << numTris << " triangles, " << tree.usedBlocks / 5 << " CWBVH8 nodes";
            }
            if (nodes.empty()) { nodes.resize(5); tris.resize(3); }

            const UINT slot = resources.swProxyRootSlot + SW_PROXY_INSTANCE_SLOT;
            if (!CreateRawBuffer(d3d, resources, nodes.data(), static_cast<UINT>(nodes.size() * 16), slot, &resources.swInstNodes, &resources.swInstNodesUpload)) return false;
            if (!CreateRawBuffer(d3d, resources, tris.data(), static_cast<UINT>(tris.size() * 16), slot + 1, &resources.swInstTris, &resources.swInstTrisUpload)) return false;

            // The top level: zeroed (no instances) until the first update
            std::vector<UINT8> zero(SW_INSTANCE_TOP_BYTES, 0);
            if (!CreateRawBuffer(d3d, resources, zero.data(), SW_INSTANCE_TOP_BYTES, slot + 2, &resources.swInstTop, &resources.swInstTopInit)) return false; // kept until cleanup: its copy is only recorded here
            CreateRawSRV(d3d, resources, resources.swInstTop, resources.swFixedSlot + 0);
            BufferDesc desc = { SW_INSTANCE_TOP_BYTES * MAX_FRAMES_IN_FLIGHT, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
            if (!CreateBuffer(d3d, desc, &resources.swInstTopUpload)) return false;
            D3D12_RANGE none = {};
            if (FAILED(resources.swInstTopUpload->Map(0, &none, reinterpret_cast<void**>(&resources.swInstTopPtr)))) return false;
            log << "\n  Moving instances: " << dynamicCount << " (" << resources.swDynamicDraws.size() << " primitives)";
            return true;
        }

        // The top level over the instances, for this frame. Two binary BVHs over their world bounds (median splits on
        // the longest axis) share its nodes: one over the instances that stay put, built once (and again whenever
        // their set changes: swInstStaticDirty), and one over those that move, rebuilt every frame. Every instance's
        // record (world to object, BLAS root, flags, cluster LOD BLAS root) is written every frame: its LOD and whether
        // it is culled (too small to matter from here) follow the camera with no BVH build.
        namespace
        {
            struct TopItem
            {
                float lo[3], hi[3], c[3];
                UINT  instance;
                float record[12];  // world to object rows
                float scale;       // the transform's largest axis scale
                float radius;      // of the world bounds
                bool  mirrored, emissive;
                UINT  cellRoot = 0xFFFFFFFFu; // a cluster LOD cell (ClusterBVH_D3D12.cpp): its BVH's root, else ~0u
                UINT  cellId = 0;
                bool  cellStale = false;
            };
            struct TopState
            {
                std::vector<UINT>    candidates;   // the instances that may be traced as instances this frame (see UpdateSoftwareInstances)
                std::vector<UINT>    liveWords;    // per scene instance: the shader's live word
                std::vector<TopItem> statics;      // in leaf order
                std::vector<float>   staticNodes;  // 8 floats per node, children and records absolute
                std::vector<bool>    meshEmissive;
                bool                 built = false;
            } g_top;

            TopItem MakeTopItem(const Scenes::Scene& scene, UINT i, const std::vector<bool>& meshEmissive)
            {
                const Scenes::MeshInstance& instance = scene.instances[i];
                const Scenes::Mesh& mesh = scene.meshes[instance.meshIndex];
                const float (*m)[4] = instance.transform;
                TopItem it = {};
                for (int a = 0; a < 3; a++) { it.lo[a] = 1e30f; it.hi[a] = -1e30f; }
                for (int corner = 0; corner < 8; corner++)
                {
                    const float p[3] = { (corner & 1) ? mesh.boundingBox.max.x : mesh.boundingBox.min.x,
                                         (corner & 2) ? mesh.boundingBox.max.y : mesh.boundingBox.min.y,
                                         (corner & 4) ? mesh.boundingBox.max.z : mesh.boundingBox.min.z };
                    for (int a = 0; a < 3; a++)
                    {
                        const float w = m[a][0] * p[0] + m[a][1] * p[1] + m[a][2] * p[2] + m[a][3];
                        it.lo[a] = (std::min)(it.lo[a], w); it.hi[a] = (std::max)(it.hi[a], w);
                    }
                }
                float r2 = 0.f;
                for (int a = 0; a < 3; a++) { it.c[a] = 0.5f * (it.lo[a] + it.hi[a]); r2 += 0.25f * (it.hi[a] - it.lo[a]) * (it.hi[a] - it.lo[a]); }
                it.radius = std::sqrt(r2);
                it.instance = i;
                // World to object: the inverse of the instance's 3x4
                const float a00 = m[0][0], a01 = m[0][1], a02 = m[0][2], a10 = m[1][0], a11 = m[1][1], a12 = m[1][2], a20 = m[2][0], a21 = m[2][1], a22 = m[2][2];
                const float c00 = a11 * a22 - a12 * a21, c01 = a02 * a21 - a01 * a22, c02 = a01 * a12 - a02 * a11;
                const float c10 = a12 * a20 - a10 * a22, c11 = a00 * a22 - a02 * a20, c12 = a02 * a10 - a00 * a12;
                const float c20 = a10 * a21 - a11 * a20, c21 = a01 * a20 - a00 * a21, c22 = a00 * a11 - a01 * a10;
                const float det = a00 * c00 + a01 * c10 + a02 * c20;
                const float inv = (std::fabs(det) > 1e-20f) ? 1.f / det : 0.f;
                const float r[3][3] = { { c00 * inv, c01 * inv, c02 * inv }, { c10 * inv, c11 * inv, c12 * inv }, { c20 * inv, c21 * inv, c22 * inv } };
                for (int row = 0; row < 3; row++)
                {
                    for (int col = 0; col < 3; col++) it.record[row * 4 + col] = r[row][col];
                    it.record[row * 4 + 3] = -(r[row][0] * m[0][3] + r[row][1] * m[1][3] + r[row][2] * m[2][3]);
                }
                it.mirrored = det < 0.f;
                for (int c = 0; c < 3; c++) it.scale = (std::max)(it.scale, std::sqrt(m[0][c] * m[0][c] + m[1][c] * m[1][c] + m[2][c] * m[2][c]));
                it.emissive = meshEmissive[instance.meshIndex];
                return it;
            }

            // A binary BVH over items (reordered into leaf order), appended to nodes: its nodes' indices start at
            // nodeBase, its leaves' records at recordBase. Returns its node count.
            // The median split along the centres' longest axis, over a compact copy of the items (bounds, centre, index):
            // the tighter tree while there are few items (d-20k's 870 instances and 2 cells: a trace of 1.56 ms
            // against 1.73 ms for the Morton build), at a cost that grows as n log n with a rescan per level.
            UINT BuildTopMedian(std::vector<TopItem>& items, UINT nodeBase, UINT recordBase, UINT maxNodes, std::vector<float>& nodes)
            {
                struct Prim { float lo[3], hi[3], c[3]; UINT index; };
                static std::vector<Prim> prims; // (kept: the frame thread's alone)
                prims.resize(items.size());
                for (UINT i = 0; i < static_cast<UINT>(items.size()); i++)
                {
                    const TopItem& it = items[i];
                    Prim& p = prims[i];
                    for (int a = 0; a < 3; a++) { p.lo[a] = it.lo[a]; p.hi[a] = it.hi[a]; p.c[a] = it.c[a]; }
                    p.index = i;
                }
                struct Task { UINT node, first, count; };
                static std::vector<Task> stack;
                stack.clear();
                UINT nodeCount = 1;
                const size_t base = nodes.size();
                nodes.resize(base + 8 * (std::min)(static_cast<size_t>(maxNodes), 2 * items.size()));
                stack.push_back({ 0, 0, static_cast<UINT>(items.size()) });
                while (!stack.empty())
                {
                    const Task t = stack.back(); stack.pop_back();
                    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f }, clo[3] = { 1e30f, 1e30f, 1e30f }, chi[3] = { -1e30f, -1e30f, -1e30f };
                    for (UINT k = t.first; k < t.first + t.count; k++)
                    {
                        const Prim& it = prims[k];
                        for (int a = 0; a < 3; a++)
                        {
                            lo[a] = (std::min)(lo[a], it.lo[a]); hi[a] = (std::max)(hi[a], it.hi[a]);
                            clo[a] = (std::min)(clo[a], it.c[a]); chi[a] = (std::max)(chi[a], it.c[a]);
                        }
                    }
                    float n[8];
                    for (int a = 0; a < 3; a++) { n[a] = lo[a]; n[4 + a] = hi[a]; }
                    if (t.count <= 1 || nodeCount + 2 > maxNodes) // one instance a leaf: its own bounds are tested before its BVH is entered
                    {
                        n[3] = AsFloat(recordBase + t.first); n[7] = AsFloat(t.count); // a leaf: records [first, first + count)
                    }
                    else
                    {
                        int axis = 0;
                        for (int a = 1; a < 3; a++) if (chi[a] - clo[a] > chi[axis] - clo[axis]) axis = a;
                        const UINT half = t.count / 2;
                        std::nth_element(prims.begin() + t.first, prims.begin() + t.first + half, prims.begin() + t.first + t.count,
                            [axis](const Prim& x, const Prim& y) { return x.c[axis] < y.c[axis]; });
                        const UINT left = nodeCount; nodeCount += 2;
                        n[3] = AsFloat(nodeBase + left); n[7] = AsFloat(0u); // interior: children left and left + 1
                        stack.push_back({ left, t.first, half });
                        stack.push_back({ left + 1, t.first + half, t.count - half });
                    }
                    memcpy(&nodes[base + t.node * 8], n, sizeof(n));
                }
                nodes.resize(base + nodeCount * 8);
                static std::vector<TopItem> sorted; // (kept: the frame thread's alone)
                sorted.resize(items.size());
                for (size_t k = 0; k < prims.size(); k++) sorted[k] = items[prims[k].index];
                items.swap(sorted);
                return nodeCount;
            }

            // Up to this many items the median split (tighter, at about 0.15 ms for 1,000), above it the Morton build
            // (linear but for one sort: 17,600 moving instances 6.6 to 2.5 ms a frame, 65,536 34 to 10 ms)
            static constexpr size_t SW_TOP_MEDIAN_MAX = 2048;

            UINT BuildTop(std::vector<TopItem>& items, UINT nodeBase, UINT recordBase, UINT maxNodes, std::vector<float>& nodes)
            {
                if (items.empty()) return 0;
                if (items.size() <= SW_TOP_MEDIAN_MAX) return BuildTopMedian(items, nodeBase, recordBase, maxNodes, nodes);
                // Morton order, split top down where the sorted codes first differ (as Karras's LBVH), bounds bottom up:
                // one sort of 8-byte keys and linear passes. A median split over the items rescanned every item at
                // every level: 4.1 ms a frame for 15,000 moving instances.
                const UINT count = static_cast<UINT>(items.size());
                float clo[3] = { 1e30f, 1e30f, 1e30f }, chi[3] = { -1e30f, -1e30f, -1e30f };
                for (const TopItem& it : items) for (int a = 0; a < 3; a++) { clo[a] = (std::min)(clo[a], it.c[a]); chi[a] = (std::max)(chi[a], it.c[a]); }
                float scale[3];
                for (int a = 0; a < 3; a++) scale[a] = (chi[a] > clo[a]) ? 1023.f / (chi[a] - clo[a]) : 0.f;
                const auto expand = [](UINT v) { v = (v * 0x00010001u) & 0xFF0000FFu; v = (v * 0x00000101u) & 0x0F00F00Fu; v = (v * 0x00000011u) & 0xC30C30C3u; return (v * 0x00000005u) & 0x49249249u; };
                static std::vector<uint64_t> keys; // (kept: the frame thread's alone, as the others here)
                keys.resize(count);
                for (UINT i = 0; i < count; i++)
                {
                    UINT q[3];
                    for (int a = 0; a < 3; a++) q[a] = (std::min)(static_cast<UINT>((std::max)((items[i].c[a] - clo[a]) * scale[a], 0.f)), 1023u);
                    keys[i] = (static_cast<uint64_t>(expand(q[0]) * 4u + expand(q[1]) * 2u + expand(q[2])) << 32) | i;
                }
                std::sort(keys.begin(), keys.end());
                const auto code = [&](UINT k) { return static_cast<UINT>(keys[k] >> 32); };
                struct Split { UINT first, count, left, depth; }; // left: the first child's index, ~0u for a leaf
                static std::vector<Split> tree;
                tree.clear(); tree.reserve(2 * static_cast<size_t>(count));
                tree.push_back({ 0, count, ~0u, 0u });
                // (children are made after their parent, so their indices are higher)
                for (UINT t = 0; t < static_cast<UINT>(tree.size()); t++)
                {
                    const UINT first = tree[t].first, n = tree[t].count, depth = tree[t].depth;
                    if (n <= 1 || tree.size() + 2 > maxNodes) continue; // one instance a leaf: its own bounds are tested before its BVH is entered
                    UINT split = first + n / 2;
                    const UINT a = code(first), b = code(first + n - 1);
                    // Past depth 16, halves of the (Morton sorted, so still compact) range: the tree stays within the
                    // traversal's stack (SWK_TOP_STACK_SIZE, 32) however the codes fall, for up to 65,536 items
                    if (a != b && depth < 16u)
                    {
                        int bit = 31;
                        while ((((a ^ b) >> bit) & 1u) == 0u) bit--;
                        UINT lo = first + 1, hi = first + n - 1; // the first with that bit set (code(first) has it clear)
                        while (lo < hi) { const UINT mid = (lo + hi) / 2; if ((code(mid) >> bit) & 1u) hi = mid; else lo = mid + 1; }
                        split = lo;
                    }
                    tree[t].left = static_cast<UINT>(tree.size());
                    tree.push_back({ first, split - first, ~0u, depth + 1u });
                    tree.push_back({ split, first + n - split, ~0u, depth + 1u });
                }
                const UINT nodeCount = static_cast<UINT>(tree.size());
                const size_t base = nodes.size();
                nodes.resize(base + static_cast<size_t>(nodeCount) * 8);
                for (UINT t = nodeCount; t-- > 0;)
                {
                    float* n = &nodes[base + static_cast<size_t>(t) * 8];
                    const Split& s = tree[t];
                    if (s.left == ~0u)
                    {
                        float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
                        for (UINT k = s.first; k < s.first + s.count; k++)
                        {
                            const TopItem& it = items[static_cast<UINT>(keys[k])];
                            for (int a = 0; a < 3; a++) { lo[a] = (std::min)(lo[a], it.lo[a]); hi[a] = (std::max)(hi[a], it.hi[a]); }
                        }
                        for (int a = 0; a < 3; a++) { n[a] = lo[a]; n[4 + a] = hi[a]; }
                        n[3] = AsFloat(recordBase + s.first); n[7] = AsFloat(s.count); // a leaf: records [first, first + count)
                    }
                    else
                    {
                        const float* l = &nodes[base + static_cast<size_t>(s.left) * 8];
                        const float* r = l + 8;
                        for (int a = 0; a < 3; a++) { n[a] = (std::min)(l[a], r[a]); n[4 + a] = (std::max)(l[4 + a], r[4 + a]); }
                        n[3] = AsFloat(nodeBase + s.left); n[7] = AsFloat(0u); // interior: children left and left + 1
                    }
                }
                static std::vector<TopItem> sorted; // (kept: the frame thread's alone)
                sorted.resize(items.size());
                for (UINT k = 0; k < count; k++) sorted[k] = items[static_cast<UINT>(keys[k])];
                items.swap(sorted);
                return nodeCount;
            }

        }

        void UpdateSoftwareInstances(Globals& d3d, Resources& resources, const Scenes::Scene& scene)
        {
            if (!resources.swInstTop || !resources.swInstTopPtr) return;
            if (g_top.meshEmissive.size() != scene.meshes.size())
            {
                g_top.meshEmissive.assign(scene.meshes.size(), false);
                for (size_t m = 0; m < scene.meshes.size(); m++)
                    for (const Scenes::MeshPrimitive& mp : scene.meshes[m].primitives)
                    {
                        if (mp.material < 0) continue;
                        const auto& mat = scene.materials[mp.material].data;
                        if (mat.emissiveTexIdx >= 0 || mat.emissiveColor.x + mat.emissiveColor.y + mat.emissiveColor.z > 0.f) g_top.meshEmissive[m] = true;
                    }
                g_top.built = false;
            }
            const auto usable = [&](const Scenes::MeshInstance& instance) { return instance.dynamic && instance.present && resources.swInstMeshRoot[instance.meshIndex] != ~0u; };
            // The instances at rest, as instances: for the paths that do not trace cluster LOD's cells (which hold them
            // for its rays). Rebuilt when their set changes, so not while the cells are live: nothing reads it then.
            static uint32_t staticEpoch = 0xFFFFFFFFu;
            // (the voxel clipmap: the static scene is its, not the cells'; every moving instance, resting or not, is traced
            // as one, in the movers' tree, which is the one the cluster kernel reads)
            // (RTXGI_SW_VOXEL_TRISHADOW=1, an experiment: the cells stay, for the shadow rays, SoftwareRayGen.hlsl)
            static const bool voxelTriShadow = getenv("RTXGI_SW_VOXEL_TRISHADOW") && atoi(getenv("RTXGI_SW_VOXEL_TRISHADOW")) != 0;
            // (RTXGI_SW_VOXEL_HYBRID=N: so too, for the finest N cascades' probe rays, which trace triangles)
            static const bool voxelHybrid = getenv("RTXGI_SW_VOXEL_HYBRID") && atoi(getenv("RTXGI_SW_VOXEL_HYBRID")) > 0;
            // (RTXGI_SW_VOXEL_CELLS=1: so too: the voxels are built from the cells, and voxel rays pass over them)
            static const bool voxelCells = getenv("RTXGI_SW_VOXEL_CELLS") && atoi(getenv("RTXGI_SW_VOXEL_CELLS")) != 0;
            const bool voxels = d3d.softwareVoxels && !voxelTriShadow && !voxelHybrid && !voxelCells;
            if (!voxels && resources.swVoxels) g_voxelsStale = true;  // (UpdateSoftwareVoxels: when they are back, built again whole)
            const bool cellsLive = !voxels && d3d.softwareClusters && resources.swClusterFlatLive;
            if (cellsLive || voxels) { if (!g_top.statics.empty()) { g_top.statics.clear(); g_top.staticNodes.clear(); } g_top.built = false; }
            else if (!g_top.built || resources.swInstStaticDirty || staticEpoch != scene.staticEpoch)
            {
                const auto start = std::chrono::high_resolution_clock::now();
                g_top.statics.clear(); g_top.staticNodes.clear();
                UINT staticOmitted = 0;
                for (UINT i = 0; i < static_cast<UINT>(scene.instances.size()); i++)
                {
                    if (!usable(scene.instances[i]) || scene.instances[i].moving) continue;
                    if (g_top.statics.size() >= SW_INSTANCE_MAX) { staticOmitted++; continue; }
                    g_top.statics.push_back(MakeTopItem(scene, i, g_top.meshEmissive));
                }
                resources.swInstOmitted = (std::max)(resources.swInstOmitted, staticOmitted);
                BuildTop(g_top.statics, 0, 0, 2 * SW_INSTANCE_MAX, g_top.staticNodes);
                g_top.built = true; resources.swInstStaticDirty = false; staticEpoch = scene.staticEpoch;
                resources.swInstStaticMs = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count());
            }
            const auto liveId = [&](UINT i) -> UINT { return cellsLive ? SWLiveCell(resources, scene, i) : 0u; };
            const auto start = std::chrono::high_resolution_clock::now();
            // Those that move: every frame
            static std::vector<TopItem> movers; movers.clear(); // (kept: the frame thread's alone)
            const UINT staticCount = static_cast<UINT>(g_top.statics.size()), staticNodes = static_cast<UINT>(g_top.staticNodes.size() / 8);
            const auto& eyePos = scene.GetActiveCamera().data.position;
            float eye[3] = { eyePos.x, eyePos.y, eyePos.z };
            UINT culled = 0;
            // (the point the cells' cut was taken for, so that both cull alike)
            if (cellsLive) for (int a = 0; a < 3; a++) eye[a] = resources.swClusterEye[a];
            UINT omitted = 0;
            // The instances to look at: with the cells live, those that can be traced as instances and that no live
            // cell build holds as they are (moving, or waiting for a cell) and that the last snapshot did not cull
            // for their size; without, those that move. The list (and the shader's live words) only changes when an
            // instance changes state (Scene::staticEpoch) or a snapshot is applied: every instance is looked at then,
            // and only the list's on the other frames.
            const UINT liveCount = (std::min)(static_cast<UINT>(scene.instances.size()), SW_LIVE_MAX);
            {
                static uint32_t seenEpoch = 0xFFFFFFFFu;
                static UINT seenLive = 0xFFFFFFFFu;
                static size_t seenCount = ~static_cast<size_t>(0);
                static bool seenCells = false;
                static bool seenVoxels = false;  // (the probe rays' geometry switched: the voxels take every instance, the triangles only some)
                if (seenEpoch != scene.staticEpoch || seenLive != resources.swClusterLiveEpoch || seenCount != scene.instances.size() || seenCells != cellsLive || seenVoxels != voxels || g_top.liveWords.size() != liveCount)
                {
                    seenEpoch = scene.staticEpoch; seenLive = resources.swClusterLiveEpoch; seenCount = scene.instances.size(); seenCells = cellsLive; seenVoxels = voxels;
                    g_top.candidates.clear();
                    g_top.liveWords.assign(liveCount, 0u);
                    for (UINT i = 0; i < static_cast<UINT>(scene.instances.size()); i++)
                    {
                        const Scenes::MeshInstance& instance = scene.instances[i];
                        const UINT id = liveId(i);
                        if (i < liveCount) g_top.liveWords[i] = id;
                        if (!usable(instance)) continue;
                        if (voxels || (cellsLive ? (id == 0u && SWCanInstance(resources, instance)) : instance.moving)) g_top.candidates.push_back(i);
                    }
                }
            }
            for (const UINT i : g_top.candidates)
            {
                // One that came to rest stays an instance until the cells that hold it are live (it would be gone from the
                // rays' scene for a snapshot's time otherwise)
                const Scenes::MeshInstance& instance = scene.instances[i];
                if (!usable(instance)) continue;
                if (cellsLive)
                {
                    // One that cannot be traced as an instance is the cells' alone. One that can is, while it moves
                    // or no live cell build holds it as it is.
                    if (!SWCanInstance(resources, instance) || liveId(i) != 0u) continue;
                }
                else if (!instance.moving && !voxels) continue;
                if (staticCount + movers.size() >= SW_INSTANCE_MAX) { omitted++; continue; }
                // Too small to matter from here (its bounds' radius over its distance): left out. Lights stay.
                const TopItem item = MakeTopItem(scene, i, g_top.meshEmissive);
                float d2 = 0.f;
                for (int a = 0; a < 3; a++) { const float d = (std::max)((std::max)(item.lo[a] - eye[a], eye[a] - item.hi[a]), 0.f); d2 += d * d; }
                if (!item.emissive && item.radius < d3d.instanceCullSize * (std::max)(std::sqrt(d2), 0.01f)) { culled++; continue; }
                movers.push_back(item);
            }
            // With them, cluster LOD's cells (ClusterBVH_D3D12.cpp): what its rays trace in place of the instances
            // that stay put. World space BVHs: records with no transform. One tree over both, so that a ray meets
            // cells and moving instances front to back.
            resources.swVoxelEye[0] = eyePos.x; resources.swVoxelEye[1] = eyePos.y; resources.swVoxelEye[2] = eyePos.z;
            const size_t moverCount = movers.size();
            const size_t cellCount = voxels ? 0 : resources.swClusterCells.size();
            movers.resize(moverCount + cellCount);
            for (size_t k = 0; k < cellCount; k++)
            {
                const SWClusterCell& cell = resources.swClusterCells[k];
                TopItem& it = movers[moverCount + k];
                it = {};
                for (int a = 0; a < 3; a++) { it.lo[a] = cell.lo[a]; it.hi[a] = cell.hi[a]; it.c[a] = 0.5f * (cell.lo[a] + cell.hi[a]); }
                memcpy(it.record, cell.toCell, sizeof(cell.toCell));
                it.cellRoot = cell.root;
                it.cellId = cell.id;
                it.cellStale = cell.stale;
            }
            std::vector<float> moverNodes;
            const UINT moverNodeCount = BuildTop(movers, staticNodes, staticCount, 2 * (SW_INSTANCE_MAX + SW_CELL_MAX) - staticNodes, moverNodes);

            float* out = reinterpret_cast<float*>(resources.swInstTopPtr + d3d.frameIndex * SW_INSTANCE_TOP_BYTES);
            UINT* outU = reinterpret_cast<UINT*>(out);
            const UINT recordBase = 1 + 2 * (staticNodes + moverNodeCount), total = staticCount + static_cast<UINT>(movers.size());
            if (staticNodes) memcpy(out + 4, g_top.staticNodes.data(), g_top.staticNodes.size() * sizeof(float));
            if (moverNodeCount) memcpy(out + 4 + staticNodes * 8, moverNodes.data(), moverNodes.size() * sizeof(float));
            float* instOut = out + 4 * recordBase;

            for (UINT k = 0; k < total; k++)
            {
                const TopItem& it = k < staticCount ? g_top.statics[k] : movers[k - staticCount];
                float* o = instOut + k * 16;
                memcpy(o, it.record, sizeof(it.record));
                if (it.cellRoot != 0xFFFFFFFFu)
                {
                    // A cell: its build's id, for its instances' live words, which its triangles are checked against
                    // only while it holds an instance that has changed since (8)
                    o[12] = AsFloat(it.cellId); o[13] = AsFloat(0u); o[14] = AsFloat(4u | (it.cellStale ? 8u : 0u));
                    o[15] = AsFloat(it.cellRoot);
                    continue;
                }
                const int meshIndex = scene.instances[it.instance].meshIndex;
                float d2 = 0.f;
                for (int a = 0; a < 3; a++) { const float d = (std::max)((std::max)(it.lo[a] - eye[a], eye[a] - it.hi[a]), 0.f); d2 += d * d; }
                const float distance = (std::max)(std::sqrt(d2), 0.01f);
                // Too small to matter from here (its bounds' radius over its distance): no ray enters it. Lights stay.
                const bool cull = !it.emissive && it.radius < d3d.instanceCullSize * distance;
                culled += cull ? 1 : 0;
                // Its cluster LOD BLAS (ClusterBVH_D3D12.cpp): the coarsest whose error, over the distance from the
                // camera to its bounds, is within the threshold (as the cut of the static scene is selected)
                UINT lodRoot = 0xFFFFFFFFu;
                if (meshIndex < static_cast<int>(resources.swClusterLodRoots.size()) && !resources.swClusterLodRoots[meshIndex].empty())
                {
                    const float allowed = d3d.clusterError * distance / (std::max)(it.scale, 1e-12f);
                    const std::vector<float>& errors = resources.swClusterLodErrors[meshIndex];
                    size_t level = 0;
                    while (d3d.clusterInstanceLod && level + 1 < errors.size() && errors[level + 1] <= allowed) level++;
                    lodRoot = resources.swClusterLodRoots[meshIndex][level];
                }
                o[12] = AsFloat(resources.swInstMeshRoot[meshIndex]);
                o[13] = AsFloat(it.instance);
                o[14] = AsFloat((it.mirrored ? 1u : 0u) | (cull ? 2u : 0u));
                o[15] = AsFloat(lodRoot);
            }
            // The header: the two roots (~0u: none), where the records start, how many
            outU[0] = staticNodes ? 0u : 0xFFFFFFFFu; outU[1] = moverNodeCount ? staticNodes : 0xFFFFFFFFu; outU[2] = recordBase;
            // The live words (SWKernel.hlsl): per scene instance, the cell build that holds it as it is now
            const UINT liveBase = recordBase + 4 * total;
            outU[3] = liveBase;
            if (liveCount) memcpy(&outU[liveBase * 4], g_top.liveWords.data(), static_cast<size_t>(liveCount) * sizeof(UINT));
            for (UINT i = liveCount; i < ((liveCount + 3) & ~3u); i++) outU[liveBase * 4 + i] = 0u;
            resources.swInstCount = total - static_cast<UINT>(cellCount); resources.swInstCulled = culled;
            resources.swInstOmitted = (std::max)(resources.swInstOmitted, omitted); // (the most since the log last took it)
            d3d.instCount = resources.swInstCount; d3d.instCulled = culled; d3d.instStaticMs = resources.swInstStaticMs;
            resources.swInstTopMs = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count());
            d3d.instTopMs = d3d.instTopMs > 0.f ? 0.95f * d3d.instTopMs + 0.05f * resources.swInstTopMs : resources.swInstTopMs;

            const UINT bytes = ALIGN(256, 16 * (recordBase + 4 * total + (liveCount + 3) / 4));
            ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resources.swInstTop;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_GENERIC_READ;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            cmd->ResourceBarrier(1, &barrier);
            cmd->CopyBufferRegion(resources.swInstTop, 0, resources.swInstTopUpload, d3d.frameIndex * SW_INSTANCE_TOP_BYTES, (std::min)(bytes, SW_INSTANCE_TOP_BYTES));
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
            cmd->ResourceBarrier(1, &barrier);
        }

        bool CreateSoftwareRT(Globals& d3d, Resources& resources, const Scenes::Scene& scene, std::ofstream& log)
        {
            // Every triangle in world space, in TLAS instance order, with its instance, geometry and primitive.
            std::vector<tinybvh::bvhvec4> positions;
            std::vector<UINT> ids; // 3 per triangle: instance index, geometry index | flags, primitive index
            for (UINT instanceIndex = 0; instanceIndex < static_cast<UINT>(scene.instances.size()); instanceIndex++)
            {
                const Scenes::MeshInstance& instance = scene.instances[instanceIndex];
                if (instance.dynamic) continue; // moving instances are in the instance BVHs (UpdateSoftwareInstances)
                const Scenes::Mesh& mesh = scene.meshes[instance.meshIndex];
                const float (*m)[4] = instance.transform;
                const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                                - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                                + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
                for (UINT geometryIndex = 0; geometryIndex < static_cast<UINT>(mesh.primitives.size()); geometryIndex++)
                {
                    const Scenes::MeshPrimitive& primitive = mesh.primitives[geometryIndex];
                    const UINT geometry = geometryIndex | (primitive.opaque ? SW_GEOMETRY_OPAQUE : 0) | (det < 0.f ? SW_GEOMETRY_MIRRORED : 0);
                    for (size_t i = 0; i + 2 < primitive.indices.size(); i += 3)
                    {
                        for (size_t k = 0; k < 3; k++)
                        {
                            const auto& p = primitive.vertices[primitive.indices[i + k]].position;
                            positions.emplace_back(
                                m[0][0] * p.x + m[0][1] * p.y + m[0][2] * p.z + m[0][3],
                                m[1][0] * p.x + m[1][1] * p.y + m[1][2] * p.z + m[1][3],
                                m[2][0] * p.x + m[2][1] * p.y + m[2][2] * p.z + m[2][3],
                                0.f);
                        }
                        ids.push_back(instanceIndex);
                        ids.push_back(geometry);
                        ids.push_back(static_cast<UINT>(i / 3));
                    }
                }
            }
            const UINT numTriangles = static_cast<UINT>(ids.size() / 3);

            std::vector<tinybvh::bvhvec4> nodes(5), tris(3); // an empty tree: traversal finds no children
            if (numTriangles > 0)
            {
                tinybvh::BVH8_CWBVH tree;
                tree.Build(positions.data(), numTriangles);
                // TinyBVH reorders the triangles and keeps the original index in v0.w: put the hit shader ids in the w's
                for (uint32_t i = 0; i < tree.usedTriBlocks; i += 3)
                {
                    const UINT id = AsUint(tree.bvh8Tris[i + 2].w);
                    tree.bvh8Tris[i + 0].w = AsFloat(ids[id * 3 + 0]);
                    tree.bvh8Tris[i + 1].w = AsFloat(ids[id * 3 + 1]);
                    tree.bvh8Tris[i + 2].w = AsFloat(ids[id * 3 + 2]);
                }
                nodes.assign(tree.bvh8Data, tree.bvh8Data + tree.usedBlocks);
                tris.assign(tree.bvh8Tris, tree.bvh8Tris + tree.usedTriBlocks);
            }
            log << "\n  Software ray tracing BVH: " << nodes.size() / 5 << " CWBVH8 nodes, " << numTriangles << " triangles";
            resources.swNumTriangles = numTriangles;
            resources.swNumTriSlots = (numTriangles > 0) ? static_cast<UINT>(tris.size() / 3) : 0;

            // After the scene index and vertex buffer SRVs (see CreateDescriptorHeaps)
            const UINT nodesSlot = DescriptorHeapOffsets::SRV_INDICES + (2 * scene.numMeshPrimitives);
            const UINT trisSlot = nodesSlot + 1;
            if (!CreateRawBuffer(d3d, resources, nodes.data(), static_cast<UINT>(nodes.size() * 16), nodesSlot, &resources.swNodes, &resources.swNodesUpload)) return false;
            if (!CreateRawBuffer(d3d, resources, tris.data(), static_cast<UINT>(tris.size() * 16), trisSlot, &resources.swTris, &resources.swTrisUpload)) return false;
        #ifdef GFX_NAME_OBJECTS
            resources.swNodes->SetName(L"Software RT CWBVH8 Nodes");
            resources.swTris->SetName(L"Software RT CWBVH8 Triangles");
        #endif
            resources.swNodesIndex = nodesSlot - DescriptorHeapOffsets::SRV_BYTEADDRESS_START;
            resources.swTrisIndex = trisSlot - DescriptorHeapOffsets::SRV_BYTEADDRESS_START;

            // The scene's bounds (the proxy's shells without cascades)
            float lo[3] = { 0.f, 0.f, 0.f }, hi[3] = { 1.f, 1.f, 1.f };
            if (!positions.empty())
            {
                for (int a = 0; a < 3; a++) lo[a] = hi[a] = positions[0][a];
                for (const tinybvh::bvhvec4& p : positions)
                {
                    for (int a = 0; a < 3; a++) { lo[a] = (std::min)(lo[a], p[a]); hi[a] = (std::max)(hi[a], p[a]); }
                }
            }
            for (int a = 0; a < 3; a++) { resources.swGeometry.boundsMin[a] = lo[a]; resources.swGeometry.boundsMax[a] = hi[a]; }

            // The ray tracing proxy, 21 slots on (SW_PROXY_OFFSET in SoftwareRayGen.hlsl; the 19 between are unused)
            if (!CreateSoftwareProxy(d3d, resources, scene, nodesSlot + 21, log)) return false;
            if (!CreateSoftwareInstances(d3d, resources, scene, log)) return false;
            if (!CreateClusterBVH(d3d, resources, scene, log)) return false;
            return true;
        }

        // ---[ Ray tracing proxy ]---
        // The scene simplified for probe rays with meshoptimizer, with albedo baked into its vertices on the GPU
        // (shaders/ProxyBakeRGS.hlsl). Opaque geometry is welded by position and simplified in world space, within
        // d3d.proxyError world units (and down to d3d.proxyRatio of its triangles, if set). Alpha tested triangles get
        // the opaque approximation: the bake measures the share of each one that passes the alpha test and the
        // albedo of that part, then each is scaled about its centroid by sqrt(coverage) and traced as opaque.
        // Its CWBVH8 is built once the coverage is read back, a few frames after the first bake.

        static const UINT PROXY_ALPHA = 0x80000000u;    // ProxyVertex::material: one of an alpha tested triangle's own three
        static const UINT PROXY_VERTEX_BYTES = 64;

        // Must match shaders/include/Proxy.hlsl
        struct ProxyVertex
        {
            float albedo[3];    // baked
            UINT  first;        // the first copy of this point (same position and material): the bake averages the
                                // corners around a point into its first copy's accumulator, so a point shared by
                                // triangles has one colour (alpha: itself)
            float normal[3];
            UINT  material;     // | PROXY_ALPHA
            float uv[2];
            UINT  tri;          // its triangle (every triangle has three vertices of its own)
            float coverage;     // alpha tested: baked, the share of the triangle that passes the alpha test
            float position[3];  // world space (the bake samples the triangle with it)
            UINT  emissive;     // baked: the surface's emissive over the triangle, 9 bits a channel and a shared exponent
        };
        static_assert(sizeof(ProxyVertex) == PROXY_VERTEX_BYTES, "ProxyVertex layout");

        // Cull-only (app.proxyCull = k > 0): the connected pieces of a primitive (welded by position) whose bounds'
        // diagonal is under k x error, and that are not part of a larger cluster of such pieces, are dropped; the rest
        // are kept exactly, so shapes never distort. Returns the index count kept.
        static size_t CullSmallPieces(const UINT* indices, size_t ni, const float* wp, size_t nv, float minSize, UINT* out)
        {
            std::vector<UINT> weld(ni);
            meshopt_generateShadowIndexBuffer(weld.data(), indices, ni, wp, nv, sizeof(float) * 3, sizeof(float) * 3);
            std::vector<UINT> parent(nv);
            for (size_t v = 0; v < nv; v++) parent[v] = static_cast<UINT>(v);
            auto find = [&](UINT x) { while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; } return x; };
            for (size_t i = 0; i + 2 < ni; i += 3)
            {
                const UINT a = find(weld[i]);
                parent[find(weld[i + 1])] = a;
                parent[find(weld[i + 2])] = a;
            }
            std::vector<float> box(nv * 6, 0.f);
            std::vector<uint8_t> seen(nv, 0);
            for (size_t i = 0; i < ni; i++)
            {
                const UINT r = find(weld[i]); const float* p = &wp[indices[i] * 3]; float* b = &box[r * 6];
                if (!seen[r]) { seen[r] = 1; for (int a = 0; a < 3; a++) { b[a] = p[a]; b[3 + a] = p[a]; } }
                for (int a = 0; a < 3; a++) { b[a] = (std::min)(b[a], p[a]); b[3 + a] = (std::max)(b[3 + a], p[a]); }
            }
            // Small pieces next to each other are one mass (a plant's leaves, a canopy's cards): pieces whose boxes
            // come within half their own size of each other join a cluster, and a cluster as large as minSize is
            // kept whole. Only small, isolated pieces are dropped, so foliage keeps blocking light as a whole. The
            // reach is the pieces' own, not minSize's, so coarser levels never chain separate plants together.
            auto diagonal2 = [](const float* b) { const float dx = b[3] - b[0], dy = b[4] - b[1], dz = b[5] - b[2]; return dx * dx + dy * dy + dz * dz; };
            auto reach = [&](UINT r) { return 0.5f * std::sqrt(diagonal2(&box[r * 6])); };
            std::vector<UINT> smallRoots; // the roots of the small pieces
            for (size_t v = 0; v < nv; v++) if (seen[v] && find(static_cast<UINT>(v)) == v && diagonal2(&box[v * 6]) < minSize * minSize) smallRoots.push_back(static_cast<UINT>(v));
            std::vector<UINT> cluster(nv);
            for (size_t v = 0; v < nv; v++) cluster[v] = static_cast<UINT>(v);
            auto findCluster = [&](UINT x) { while (cluster[x] != x) { cluster[x] = cluster[cluster[x]]; x = cluster[x]; } return x; };
            {
                // A grid of minSize cells: each small piece is listed in the cells its box (grown by the margin) covers
                std::unordered_map<uint64_t, std::vector<UINT>> cells;
                auto key = [](int x, int y, int z) { return (static_cast<uint64_t>(x & 0x1FFFFF) << 42) | (static_cast<uint64_t>(y & 0x1FFFFF) << 21) | static_cast<uint64_t>(z & 0x1FFFFF); };
                for (UINT r : smallRoots)
                {
                    const float* b = &box[r * 6];
                    const float margin = reach(r);
                    int lo[3], hi[3];
                    for (int a = 0; a < 3; a++) { lo[a] = static_cast<int>(std::floor((b[a] - margin) / minSize)); hi[a] = static_cast<int>(std::floor((b[3 + a] + margin) / minSize)); }
                    for (int x = lo[0]; x <= hi[0]; x++) for (int y = lo[1]; y <= hi[1]; y++) for (int z = lo[2]; z <= hi[2]; z++)
                    {
                        std::vector<UINT>& list = cells[key(x, y, z)];
                        for (UINT o : list)
                        {
                            const float* c = &box[o * 6];
                            const float gap = (std::max)(margin, reach(o)); // within either piece's reach
                            bool touching = true;
                            for (int a = 0; a < 3; a++) touching = touching && (b[a] - gap <= c[3 + a]) && (c[a] - gap <= b[3 + a]);
                            if (touching) cluster[findCluster(o)] = findCluster(r);
                        }
                        list.push_back(r);
                    }
                }
            }
            // Each cluster's bounds
            std::vector<float> clusterBox(nv * 6, 0.f);
            std::vector<uint8_t> clusterSeen(nv, 0);
            for (UINT r : smallRoots)
            {
                const UINT c = findCluster(r); const float* b = &box[r * 6]; float* cb = &clusterBox[c * 6];
                if (!clusterSeen[c]) { clusterSeen[c] = 1; for (int a = 0; a < 6; a++) cb[a] = b[a]; }
                for (int a = 0; a < 3; a++) { cb[a] = (std::min)(cb[a], b[a]); cb[3 + a] = (std::max)(cb[3 + a], b[3 + a]); }
            }
            std::vector<uint8_t> isSmall(nv, 0);
            for (UINT r : smallRoots) isSmall[r] = 1;

            size_t count = 0;
            for (size_t i = 0; i + 2 < ni; i += 3)
            {
                const UINT r = find(weld[i]);
                if (isSmall[r] && diagonal2(&clusterBox[findCluster(r) * 6]) < minSize * minSize) continue;
                out[count++] = indices[i]; out[count++] = indices[i + 1]; out[count++] = indices[i + 2];
            }
            return count;
        }

        // A proxy level's geometry: the scene simplified within 'error', every triangle with three vertices of its own
        // Links each proxy vertex to the first copy of its point (every triangle has its own three): ProxyVertex::first,
        // over the opaque vertices with the same position and material
        static void LinkSharedProxyVertices(std::vector<ProxyVertex>& vertices)
        {
            struct Key { UINT p[3]; UINT material; bool operator==(const Key& o) const { return memcmp(this, &o, sizeof(Key)) == 0; } };
            struct KeyHash { size_t operator()(const Key& k) const { size_t h = 1469598103934665603ull; for (UINT u : { k.p[0], k.p[1], k.p[2], k.material }) { h ^= u; h *= 1099511628211ull; } return h; } };
            std::unordered_map<Key, UINT, KeyHash> first; // the point's first copy
            first.reserve(vertices.size());
            for (UINT v = 0; v < static_cast<UINT>(vertices.size()); v++)
            {
                ProxyVertex& pv = vertices[v];
                pv.first = v;
                if (pv.material & PROXY_ALPHA) continue;
                Key k;
                for (int a = 0; a < 3; a++) { const float f = pv.position[a] == 0.f ? 0.f : pv.position[a]; memcpy(&k.p[a], &f, 4); } // -0 is 0
                k.material = pv.material;
                pv.first = first.emplace(k, v).first->second;
            }
        }

        static void BuildProxyLevel(Globals& d3d, const Scenes::Scene& scene, float error, std::vector<ProxyVertex>& vertices, SoftwareProxyCPU& cpu, UINT& sourceTris, UINT& alphaTris)
        {
            std::vector<float> wp, wn;
            std::vector<UINT> shadow, simplified;
            for (const Scenes::MeshInstance& instance : scene.instances)
            {
                if (instance.dynamic) continue; // moving instances are in the instance BVHs
                const Scenes::Mesh& mesh = scene.meshes[instance.meshIndex];
                const float (*m)[4] = instance.transform;
                const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1])
                                - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0])
                                + m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
                for (const Scenes::MeshPrimitive& primitive : mesh.primitives)
                {
                    const size_t nv = primitive.vertices.size(), ni = (primitive.indices.size() / 3) * 3;
                    if (nv == 0 || ni == 0) continue;
                    sourceTris += static_cast<UINT>(ni / 3);
                    const UINT material = static_cast<UINT>((std::max)(primitive.material, 0));
                    const bool alpha = !primitive.opaque;
                    const UINT geometry = material | 0x80000000u /* SW_GEOMETRY_OPAQUE */ | (det < 0.f ? 0x40000000u /* SW_GEOMETRY_MIRRORED */ : 0u);

                    // World space positions and normals
                    wp.resize(nv * 3);
                    wn.resize(nv * 3);
                    for (size_t v = 0; v < nv; v++)
                    {
                        const auto& p = primitive.vertices[v].position;
                        const auto& n = primitive.vertices[v].normal;
                        float nn[3];
                        for (int a = 0; a < 3; a++)
                        {
                            wp[v * 3 + a] = m[a][0] * p.x + m[a][1] * p.y + m[a][2] * p.z + m[a][3];
                            nn[a] = m[a][0] * n.x + m[a][1] * n.y + m[a][2] * n.z;
                        }
                        const float len = (std::max)(std::sqrt(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]), 1e-12f);
                        for (int a = 0; a < 3; a++) wn[v * 3 + a] = nn[a] / len;
                    }


                    auto addVertex = [&](UINT v, UINT flags, UINT tri)
                    {
                        ProxyVertex pv = {};
                        for (int a = 0; a < 3; a++) pv.normal[a] = wn[v * 3 + a];
                        pv.material = material | flags;
                        pv.uv[0] = primitive.vertices[v].uv0.x;
                        pv.uv[1] = primitive.vertices[v].uv0.y;
                        pv.tri = tri;
                        pv.coverage = 1.f;
                        for (int a = 0; a < 3; a++) pv.position[a] = wp[v * 3 + a];
                        vertices.push_back(pv);
                        cpu.positions.insert(cpu.positions.end(), { wp[v * 3], wp[v * 3 + 1], wp[v * 3 + 2] });
                        return static_cast<UINT>(vertices.size() - 1);
                    };

                    // Cull-only: drop the small pieces, keep the rest exactly
                    const bool cullOnly = d3d.proxyCull > 0.f;
                    std::vector<UINT> kept;
                    size_t keptCount = ni;
                    const UINT* source = primitive.indices.data();
                    if (cullOnly)
                    {
                        kept.resize(ni);
                        keptCount = CullSmallPieces(primitive.indices.data(), ni, wp.data(), nv, error * d3d.proxyCull, kept.data());
                        source = kept.data();
                    }

                    if (alpha)
                    {
                        // Opaque approximation: three vertices of its own per triangle, scaled once the coverage is baked
                        for (size_t i = 0; i < keptCount; i += 3)
                        {
                            const UINT tri = static_cast<UINT>(cpu.indices.size() / 3);
                            for (size_t k = 0; k < 3; k++) cpu.indices.push_back(addVertex(source[i + k], PROXY_ALPHA, tri));
                            cpu.geometry.push_back(geometry);
                            cpu.alpha.push_back(1);
                            alphaTris++;
                        }
                        continue;
                    }

                    // Weld by position (UV seams split vertices), then simplify within the error
                    shadow.resize(ni);
                    meshopt_generateShadowIndexBuffer(shadow.data(), primitive.indices.data(), ni, wp.data(), nv, sizeof(float) * 3, sizeof(float) * 3);
                    simplified.resize(ni);
                    const float scale = meshopt_simplifyScale(wp.data(), nv, sizeof(float) * 3);
                    const float relError = (scale > 0.f) ? error / scale : 0.f;
                    const size_t target = (d3d.proxyRatio > 0.f) ? (static_cast<size_t>(ni * d3d.proxyRatio) / 3) * 3 : 0;
                    float resultError = 0.f;
                    size_t count = cullOnly ? keptCount : d3d.proxySloppy
                        ? meshopt_simplifySloppy(simplified.data(), shadow.data(), ni, wp.data(), nv, sizeof(float) * 3, nullptr, target, relError, &resultError)
                        : meshopt_simplify(simplified.data(), shadow.data(), ni, wp.data(), nv, sizeof(float) * 3, target, relError, meshopt_SimplifyPrune, &resultError);

                    if (cullOnly) std::copy(kept.begin(), kept.begin() + keptCount, simplified.begin());
                    // Three vertices of its own per triangle, so the bake can give each corner its own albedo (a
                    // tri-point filter); the triangles, and so the BVH, are the same as with shared vertices
                    for (size_t i = 0; i + 2 < count; i += 3)
                    {
                        const UINT a = simplified[i], b = simplified[i + 1], c = simplified[i + 2];
                        const float e1[3] = { wp[b * 3] - wp[a * 3], wp[b * 3 + 1] - wp[a * 3 + 1], wp[b * 3 + 2] - wp[a * 3 + 2] };
                        const float e2[3] = { wp[c * 3] - wp[a * 3], wp[c * 3 + 1] - wp[a * 3 + 1], wp[c * 3 + 2] - wp[a * 3 + 2] };
                        const float cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
                        if (cx * cx + cy * cy + cz * cz <= 0.f) continue;
                        const UINT tri = static_cast<UINT>(cpu.indices.size() / 3);
                        for (size_t k = 0; k < 3; k++) cpu.indices.push_back(addVertex(simplified[i + k], 0, tri));
                        cpu.geometry.push_back(geometry);
                        cpu.alpha.push_back(0);
                    }
                }
            }

        }

        // ---[ The proxy levels' clipmap shells ]---
        // A level's box, in its units (SoftwareProxyLevel::voxelSize): its cascade's probe volume, centred on the cascades' anchor snapped to its
        // probe spacing (without cascades: the scene's bounds)
        static void ProxyLevelBox(const Globals& d3d, const Resources& resources, UINT level, int boxMin[3], int boxMax[3])
        {
            const float size = resources.swProxy[level].voxelSize;
            if (d3d.cascadeCount <= 0)
            {
                for (int a = 0; a < 3; a++)
                {
                    boxMin[a] = static_cast<int>(std::floor(resources.swGeometry.boundsMin[a] / size)) - 1;
                    boxMax[a] = static_cast<int>(std::ceil(resources.swGeometry.boundsMax[a] / size)) + 1;
                }
                return;
            }
            const float spacing = d3d.cascadeSpacing * static_cast<float>(1u << level);
            const int perSpacing = (std::max)(1, static_cast<int>(std::lround(spacing / size)));
            for (int a = 0; a < 3; a++)
            {
                const int c = static_cast<int>(std::floor(d3d.cascadeAnchor[a] / spacing + 0.5f));
                const int half = d3d.cascadeCounts[a] / 2;
                boxMin[a] = (c - half) * perSpacing;
                boxMax[a] = (c - half + d3d.cascadeCounts[a]) * perSpacing;
            }
        }

        // ---[ The proxy's BVH: each level's triangles in its clipmap shell ]---
        // Level L's triangles that reach into its cascade's box and are not wholly inside the finer one's (the
        // coarsest level's reach out to infinity). Triangles on a shell's edge are in both levels: no cracks.
        struct ProxyLevelGeometry
        {
            std::vector<tinybvh::bvhvec4> positions; // 3 per triangle (alpha tested ones scaled by their coverage)
            std::vector<UINT> tri;                    // the triangle in its level
            std::vector<UINT> geometry;
            std::vector<float> bounds;               // 6 per triangle
        };

        struct ProxyBuild
        {
            std::vector<tinybvh::bvhvec4> nodes, tris;
            UINT levelTris[SW_PROXY_MAX_LEVELS] = {};
            UINT numTris = 0;
            std::vector<int> boxes;
            double ms = 0.0;
        };
        static ProxyLevelGeometry g_proxyGeometry[SW_PROXY_MAX_LEVELS];
        static std::future<ProxyBuild> g_proxyBuild;
        static std::vector<int> g_proxyBuiltBoxes;

        static std::vector<int> ProxyBoxes(const Globals& d3d, const Resources& resources)
        {
            std::vector<int> boxes(resources.swProxyNumLevels * 6);
            for (UINT level = 0; level < resources.swProxyNumLevels; level++) ProxyLevelBox(d3d, resources, level, &boxes[level * 6], &boxes[level * 6 + 3]);
            return boxes;
        }

        // Runs on a worker thread: reads only g_proxyGeometry (unchanged once built) and its arguments
        static ProxyBuild BuildProxyBVH(std::vector<int> boxes, std::vector<float> sizes, UINT numLevels)
        {
            const auto start = std::chrono::high_resolution_clock::now();
            ProxyBuild build;
            build.boxes = boxes;
            std::vector<tinybvh::bvhvec4> positions;
            std::vector<UINT> ids; // triangle, geometry, level
            for (UINT level = 0; level < numLevels; level++)
            {
                float lo[3], hi[3], innerLo[3], innerHi[3];
                for (int a = 0; a < 3; a++)
                {
                    lo[a] = boxes[level * 6 + a] * sizes[level];
                    hi[a] = boxes[level * 6 + 3 + a] * sizes[level];
                    if (level > 0) { innerLo[a] = boxes[(level - 1) * 6 + a] * sizes[level - 1]; innerHi[a] = boxes[(level - 1) * 6 + 3 + a] * sizes[level - 1]; }
                }
                const bool last = (level + 1 == numLevels);
                const ProxyLevelGeometry& g = g_proxyGeometry[level];
                for (size_t t = 0; t < g.tri.size(); t++)
                {
                    const float* b = &g.bounds[t * 6];
                    bool reaches = true, inside = (level > 0);
                    for (int a = 0; a < 3; a++)
                    {
                        reaches = reaches && (last || (b[a] < hi[a] && b[3 + a] > lo[a]));
                        if (level > 0) inside = inside && (b[a] >= innerLo[a] && b[3 + a] <= innerHi[a]);
                    }
                    if (!reaches || inside) continue;
                    for (int k = 0; k < 3; k++) positions.push_back(g.positions[t * 3 + k]);
                    ids.push_back(g.tri[t]);
                    ids.push_back(g.geometry[t]);
                    ids.push_back(level);
                    build.levelTris[level]++;
                }
            }
            build.numTris = static_cast<UINT>(ids.size() / 3);
            build.nodes.assign(5, tinybvh::bvhvec4(0.f, 0.f, 0.f, 0.f));
            build.tris.assign(3, tinybvh::bvhvec4(0.f, 0.f, 0.f, 0.f));
            if (build.numTris > 0)
            {
                tinybvh::BVH8_CWBVH tree;
                tree.BuildHQ(positions.data(), build.numTris); // spatial splits: the simplified triangles are large
                // (triangle in its level, material | flags, level) in the w's, as SoftwareRayGen.hlsl reads them with SW_PROXY
                for (uint32_t i = 0; i < tree.usedTriBlocks; i += 3)
                {
                    const UINT id = AsUint(tree.bvh8Tris[i + 2].w);
                    tree.bvh8Tris[i + 0].w = AsFloat(ids[id * 3 + 0]);
                    tree.bvh8Tris[i + 1].w = AsFloat(ids[id * 3 + 1]);
                    tree.bvh8Tris[i + 2].w = AsFloat(ids[id * 3 + 2]);
                }
                build.nodes.assign(tree.bvh8Data, tree.bvh8Data + tree.usedBlocks);
                build.tris.assign(tree.bvh8Tris, tree.bvh8Tris + tree.usedTriBlocks);
            }
            build.ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
            return build;
        }

        // The first proxy BVH, on a worker thread: each level's triangles from its baked vertices (the alpha tested
        // ones dropped or shrunk to their coverage), then the BVH. Reads the levels' CPU copies and mapped readbacks,
        // which the frame thread leaves alone until this is done (swProxyState 3).
        struct ProxyFirst { ProxyBuild build; std::string text; };
        static std::future<ProxyFirst> g_proxyFirst;
        static ProxyFirst BuildProxyFirst(const SoftwareProxyLevel* levels, UINT numLevels, std::vector<const ProxyVertex*> mapped, bool dither, std::vector<int> boxes, std::vector<float> sizes)
        {
            ProxyFirst first;
            for (UINT level = 0; level < numLevels; level++)
            {
                const SoftwareProxyLevel& L = levels[level];
                const ProxyVertex* baked = mapped[level];
                const SoftwareProxyCPU& cpu = L.cpu;
                ProxyLevelGeometry& g = g_proxyGeometry[level];
                g = ProxyLevelGeometry();
                const UINT numTris = static_cast<UINT>(cpu.indices.size() / 3);
                double coverageSum = 0.0;
                UINT alphaTris = 0, dropped = 0;
                for (UINT t = 0; t < numTris && t < L.bakeTris; t++)
                {
                    const UINT* idx = &cpu.indices[t * 3];
                    float s = 1.f;
                    float c[3] = { 0.f, 0.f, 0.f };
                    if (cpu.alpha[t])
                    {
                        const float coverage = (std::min)((std::max)(baked[idx[0]].coverage, 0.f), 1.f);
                        coverageSum += coverage;
                        alphaTris++;
                        if (coverage < 1.f / 64.f) { dropped++; continue; }
                        // Dithered: kept at full size, hit with its coverage as probability (SWProxyDitherAHS);
                        // else the opaque approximation, shrunk to its coverage
                        s = dither ? 1.f : std::sqrt(coverage);
                        for (int k = 0; k < 3; k++) for (int a = 0; a < 3; a++) c[a] += cpu.positions[idx[k] * 3 + a] / 3.f;
                    }
                    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
                    for (int k = 0; k < 3; k++)
                    {
                        const float* p = &cpu.positions[idx[k] * 3];
                        float q[3];
                        for (int a = 0; a < 3; a++) { q[a] = (s == 1.f) ? p[a] : c[a] + (p[a] - c[a]) * s; lo[a] = (std::min)(lo[a], q[a]); hi[a] = (std::max)(hi[a], q[a]); }
                        g.positions.emplace_back(q[0], q[1], q[2], 0.f);
                    }
                    g.tri.push_back(t);
                    g.geometry.push_back((cpu.alpha[t] && dither) ? (cpu.geometry[t] & ~0x80000000u /* SW_GEOMETRY_OPAQUE */) : cpu.geometry[t]);
                    g.bounds.insert(g.bounds.end(), { lo[0], lo[1], lo[2], hi[0], hi[1], hi[2] });
                }
                first.text += "\n  Proxy level " + std::to_string(level) + ": " + std::to_string(g.tri.size()) + " triangles; " + std::to_string(alphaTris) + " alpha tested at "
                    + std::to_string(alphaTris ? 100.0 * coverageSum / alphaTris : 0.0) + "% average coverage, " + std::to_string(dropped) + " dropped";
            }
            first.build = BuildProxyBVH(std::move(boxes), std::move(sizes), numLevels);
            return first;
        }

        // Uploads a build into a BVH set no frame in flight reads; it is live from the next frame
        static bool UploadProxyBVH(Globals& d3d, Resources& resources, ProxyBuild& build, UINT set)
        {
            for (int i = 0; i < 2; i++) { SAFE_RELEASE(resources.swProxyBVH[set][i]); SAFE_RELEASE(resources.swProxyBVHUploads[set][i]); }
            const UINT slot = resources.swProxyRootSlot + set * 2;
            if (!CreateRawBuffer(d3d, resources, build.nodes.data(), static_cast<UINT>(build.nodes.size() * 16), slot, &resources.swProxyBVH[set][0], &resources.swProxyBVHUploads[set][0])) return false;
            if (!CreateRawBuffer(d3d, resources, build.tris.data(), static_cast<UINT>(build.tris.size() * 16), slot + 1, &resources.swProxyBVH[set][1], &resources.swProxyBVHUploads[set][1])) return false;
        #ifdef GFX_NAME_OBJECTS
            resources.swProxyBVH[set][0]->SetName(L"Ray Tracing Proxy CWBVH8 Nodes");
            resources.swProxyBVH[set][1]->SetName(L"Ray Tracing Proxy CWBVH8 Triangles");
        #endif
            UINT total = 0;
            for (UINT level = 0; level < resources.swProxyNumLevels; level++) { d3d.proxyLevelTris[level] = build.levelTris[level]; total += build.levelTris[level]; }
            d3d.proxyTris = total;
            g_proxyBuiltBoxes = build.boxes;
            resources.swProxyPendingSet = static_cast<int>(set);
            resources.swProxySwapFrame = d3d.frameCounter;
            return true;
        }

        static bool CreateSoftwareProxy(Globals& d3d, Resources& resources, const Scenes::Scene& scene, UINT rootSlot, std::ofstream& log)
        {
            const auto start = std::chrono::high_resolution_clock::now();
            const UINT numLevels = (d3d.cascadeCount > 0) ? (std::min)(static_cast<UINT>(d3d.cascadeCount), SW_PROXY_MAX_LEVELS) : 1u;
            resources.swProxyNumLevels = numLevels;
            resources.swProxyRootSlot = rootSlot;
            resources.swProxyRootIndex = rootSlot - DescriptorHeapOffsets::SRV_BYTEADDRESS_START;
            resources.swProxyNodesIndex = SWPackNodes(resources.swProxyRootIndex, 0);
            d3d.proxyLevels = numLevels;

            for (UINT level = 0; level < numLevels; level++)
            {
                SoftwareProxyLevel& L = resources.swProxy[level];
                L.error = d3d.proxyError * static_cast<float>(1u << level);
                L.voxelSize = 0.05f * static_cast<float>(1u << level);
                std::vector<ProxyVertex> vertices;
                L.cpu = SoftwareProxyCPU();
                UINT sourceTris = 0, alphaTris = 0;
                BuildProxyLevel(d3d, scene, L.error, vertices, L.cpu, sourceTris, alphaTris);
                LinkSharedProxyVertices(vertices);
                L.numVerts = static_cast<UINT>(vertices.size());
                L.bakeTris = static_cast<UINT>(L.cpu.indices.size() / 3);
                resources.swProxySourceTris = sourceTris;
                d3d.proxySourceTris = sourceTris;
                if (vertices.empty()) { vertices.resize(3); L.cpu.indices.assign({ 0u, 1u, 2u }); }

                // Vertices (written by the bake) and indices (the level's third slot is unused)
                const UINT slot = rootSlot + 4 + level * SW_PROXY_LEVEL_SLOTS;
                // (then an accumulator of 16 bytes per vertex: the bake's shared points)
                std::vector<UINT8> vertexBytes(vertices.size() * (sizeof(ProxyVertex) + 16), 0);
                memcpy(vertexBytes.data(), vertices.data(), vertices.size() * sizeof(ProxyVertex));
                if (!CreateRawBuffer(d3d, resources, vertexBytes.data(), static_cast<UINT>(vertexBytes.size()), slot,
                    &L.buffers[0], &L.uploads[0], D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
                if (!CreateRawBuffer(d3d, resources, L.cpu.indices.data(), static_cast<UINT>(L.cpu.indices.size() * sizeof(UINT)), slot + 1,
                    &L.buffers[1], &L.uploads[1])) return false;
                BufferDesc desc = { ALIGN(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT, static_cast<UINT>(vertices.size() * sizeof(ProxyVertex))), 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                if (!CreateBuffer(d3d, desc, &L.readback)) return false;
            #ifdef GFX_NAME_OBJECTS
                L.buffers[0]->SetName(L"Ray Tracing Proxy Vertices");
                L.buffers[1]->SetName(L"Ray Tracing Proxy Indices");
            #endif
                log << "\n  Ray tracing proxy level " << level << ": error " << L.error << (d3d.proxySloppy ? " (sloppy)" : "") << ", " << sourceTris << " triangles to "
                    << L.bakeTris << " (" << alphaTris << " alpha tested)";
            }

            const double ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
            log << "\n  Ray tracing proxy: " << numLevels << " levels in " << ms << " ms";
            resources.swProxyState = 0;
            resources.swProxyBakeLevel = 0; resources.swProxyBakeTri = 0;
            return true;
        }

        static void ProxyVertexTransition(Globals& d3d, ID3D12Resource* buffer, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = buffer;
            barrier.Transition.StateBefore = before;
            barrier.Transition.StateAfter = after;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);
        }

        void BakeSoftwareProxy(Globals& d3d, Resources& resources, ID3D12PipelineState* pso, UINT firstLevel, UINT numLevels, UINT firstTri, UINT numTris)
        {
            if (!pso) return;
            for (UINT level = firstLevel; level < resources.swProxyNumLevels && level - firstLevel < numLevels; level++)
            {
                SoftwareProxyLevel& L = resources.swProxy[level];
                if (!L.buffers[0]) continue;
                const UINT levelTris = (std::max)(L.bakeTris, 1u);
                if (firstTri >= levelTris) continue;
                const UINT endTri = (numTris >= levelTris - firstTri) ? levelTris : firstTri + numTris;
                ProxyVertexTransition(d3d, L.buffers[0], D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                d3d.cmdList[d3d.frameIndex]->SetComputeRootUnorderedAccessView(resources.swVoxelCacheParamIndex, L.buffers[0]->GetGPUVirtualAddress());
                // A group of 64 threads per triangle of [firstTri, endTri) (firstTri a multiple of the row), sharing its
                // grid of points; they trace the full TinyBVH. The constants' depth carries the first row + 1
                // (ProxyBakeRGS.hlsl), the dispatch's is 1.
                const UINT row = SW_PROXY_BAKE_ROW;
                const UINT rows = DivRoundUp(endTri - firstTri, row);
                const UINT consts[4] = { row * 64u, rows, 1u + firstTri / row, SWPackNodes(resources.swNodesIndex, level) };
                d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(resources.swRootParamIndex, 4, consts, 0);
                d3d.cmdList[d3d.frameIndex]->SetPipelineState(pso);
                d3d.cmdList[d3d.frameIndex]->Dispatch(row, rows, 1);
                // Then, once the level's last triangle is baked, one colour per shared point: the accumulators
                // cleared, the corners around each point added to its (by their angles), then the average written to
                // every copy
                if (endTri == levelTris && resources.swProxyWeldPSO[0] && resources.swProxyWeldPSO[1] && resources.swProxyWeldPSO[2])
                {
                    D3D12_RESOURCE_BARRIER uav = {};
                    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav.UAV.pResource = L.buffers[0];
                    for (int pass = 0; pass < 3; pass++)
                    {
                        d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                        DispatchSoftwareRays(d3d, resources, resources.swProxyWeldPSO[pass], 65536, DivRoundUp((std::max)(L.numVerts, 1u), 65536u), 1, 64, 1, SWPackNodes(resources.swNodesIndex, level));
                    }
                    d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                }
                ProxyVertexTransition(d3d, L.buffers[0], D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_GENERIC_READ);
            }
        }

        bool UpdateSoftwareProxy(Globals& d3d, Resources& resources, ID3D12PipelineState* bakePSO, std::ofstream& log)
        {
            if (resources.swProxyNumLevels == 0 || !resources.swProxy[0].buffers[0]) return false;
            if (resources.swProxyState == 4) return false;
            if (resources.swProxyState == 0)
            {
                // Bake the vertices, SW_PROXY_BAKE_CHUNK triangles a frame: a triangle's bake traces its texels against
                // the full BVH (Sponza's level 0, 235,000 triangles, was 0.4 s in one frame on an RTX 4080; every level
                // at once 0.6 s, a third of the 2 s GPU timeout, enough that a slower GPU or a little more work in that
                // frame lost the device)
                if (resources.swProxyBakeLevel < resources.swProxyNumLevels)
                {
                    BakeSoftwareProxy(d3d, resources, bakePSO, resources.swProxyBakeLevel, 1, resources.swProxyBakeTri, SW_PROXY_BAKE_CHUNK);
                    resources.swProxyBakeTri += SW_PROXY_BAKE_CHUNK;
                    if (resources.swProxyBakeTri >= (std::max)(resources.swProxy[resources.swProxyBakeLevel].bakeTris, 1u)) { resources.swProxyBakeTri = 0; resources.swProxyBakeLevel++; }
                    if (resources.swProxyBakeLevel < resources.swProxyNumLevels) return false;
                }
                // Then read them back for the alpha tested triangles' coverage
                for (UINT level = 0; level < resources.swProxyNumLevels; level++)
                {
                    SoftwareProxyLevel& L = resources.swProxy[level];
                    ProxyVertexTransition(d3d, L.buffers[0], D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_COPY_SOURCE);
                    d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(L.readback, 0, L.buffers[0], 0, L.numVerts * PROXY_VERTEX_BYTES);
                    ProxyVertexTransition(d3d, L.buffers[0], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_GENERIC_READ);
                }
                resources.swProxyReadbackFrame = d3d.frameCounter;
                resources.swProxyState = 1;
                return false;
            }
            if (resources.swProxyState == 1)
            {
                // Every frame waits for the one MAX_FRAMES_IN_FLIGHT before it: the copies are done by now
                if (d3d.frameCounter < resources.swProxyReadbackFrame + MAX_FRAMES_IN_FLIGHT + 1) return false;
                // Mapped here; the triangles and the first BVH on a worker thread (here and now they were a frame of
                // 118 ms at Sponza's load). Until it is done nothing reads the levels' CPU copies or readbacks.
                std::vector<const ProxyVertex*> mapped(resources.swProxyNumLevels, nullptr);
                for (UINT level = 0; level < resources.swProxyNumLevels; level++)
                {
                    SoftwareProxyLevel& L = resources.swProxy[level];
                    D3D12_RANGE range = { 0, L.numVerts * PROXY_VERTEX_BYTES };
                    if (FAILED(L.readback->Map(0, &range, reinterpret_cast<void**>(const_cast<ProxyVertex**>(&mapped[level])))))
                    {
                        D3D12_RANGE none = {};
                        for (UINT done = 0; done < level; done++) resources.swProxy[done].readback->Unmap(0, &none); // (tried again next frame)
                        return false;
                    }
                }
                std::vector<float> sizes(resources.swProxyNumLevels);
                for (UINT level = 0; level < resources.swProxyNumLevels; level++) sizes[level] = resources.swProxy[level].voxelSize;
                g_proxyFirst = std::async(std::launch::async, BuildProxyFirst, resources.swProxy, resources.swProxyNumLevels, std::move(mapped), d3d.proxyAlphaDither, ProxyBoxes(d3d, resources), std::move(sizes));
                resources.swProxyState = 3;
                return false;
            }
            if (resources.swProxyState == 3)
            {
                if (g_proxyFirst.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
                ProxyFirst first = g_proxyFirst.get();
                for (UINT level = 0; level < resources.swProxyNumLevels; level++)
                {
                    SoftwareProxyLevel& L = resources.swProxy[level];
                    D3D12_RANGE none = {};
                    L.readback->Unmap(0, &none);
                    SAFE_RELEASE(L.readback);
                    L.cpu = SoftwareProxyCPU();
                    for (int i = 0; i < SW_PROXY_LEVEL_SLOTS; i++) SAFE_RELEASE(L.uploads[i]); // their copies are long done
                }
                log << first.text;
                ProxyBuild& build = first.build;
                if (!UploadProxyBVH(d3d, resources, build, 0)) { resources.swProxyState = 4; return false; } // (failed: no proxy; the full BVH serves)
                log << "\nRay tracing proxy CWBVH8: " << build.numTris << " triangles (";
                for (UINT level = 0; level < resources.swProxyNumLevels; level++) log << (level ? ", " : "") << build.levelTris[level];
                log << " by level), " << build.nodes.size() / 5 << " nodes; built in " << build.ms << " ms (on a worker thread)";
                log.flush();
                resources.swProxyState = 2;
                return false; // the copies above are on this frame's command list
            }

            // A BVH set uploaded last frame goes live
            if (resources.swProxyPendingSet >= 0)
            {
                resources.swProxySet = static_cast<UINT>(resources.swProxyPendingSet);
                resources.swProxyNodesIndex = SWPackNodes(resources.swProxyRootIndex + resources.swProxySet * 2, 0, false, resources.swProxySet == 1);
                resources.swProxyPendingSet = -1;
            }

            // The BVH follows the shells as they scroll: rebuilt on a worker thread, into the set not live, once no
            // frame in flight can still read that set
            const bool setFree = d3d.frameCounter >= resources.swProxySwapFrame + MAX_FRAMES_IN_FLIGHT + 1;
            if (g_proxyBuild.valid())
            {
                if (g_proxyBuild.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                {
                    ProxyBuild build = g_proxyBuild.get();
                    if (!UploadProxyBVH(d3d, resources, build, 1 - resources.swProxySet)) return false;
                    static UINT logged = 0;
                    if (logged++ < 8) log << "\nRay tracing proxy CWBVH8 rebuilt: " << build.numTris << " triangles in " << build.ms << " ms";
                }
            }
            else if (setFree && !(d3d.softwareClusters && resources.swClusterFlatLive)) // (nothing traces it while cluster LOD's cells are live)
            {
                std::vector<int> boxes = ProxyBoxes(d3d, resources);
                if (boxes != g_proxyBuiltBoxes)
                {
                    std::vector<float> sizes(resources.swProxyNumLevels);
                    for (UINT level = 0; level < resources.swProxyNumLevels; level++) sizes[level] = resources.swProxy[level].voxelSize;
                    g_proxyBuild = std::async(std::launch::async, BuildProxyBVH, boxes, sizes, resources.swProxyNumLevels);
                }
            }

            if (d3d.proxyRebake || d3d.proxyRebakeOnce)
            {
                BakeSoftwareProxy(d3d, resources, bakePSO);
                d3d.proxyRebakeOnce = false;
            }
            return true;
        }

        void CleanupSoftwareRT(Resources& resources)
        {
            SAFE_RELEASE(resources.swPersistentCounter);
            SAFE_RELEASE(resources.swPersistentZero);
            if (resources.swProbeListUpload) resources.swProbeListUpload->Unmap(0, nullptr);
            SAFE_RELEASE(resources.swProbeListUpload);
            resources.swProbeListPtr = nullptr;
            SAFE_RELEASE(resources.swNodes);
            SAFE_RELEASE(resources.swNodesUpload);
            SAFE_RELEASE(resources.swTris);
            SAFE_RELEASE(resources.swTrisUpload);
            if (g_proxyBuild.valid()) g_proxyBuild.wait();
            g_proxyBuild = std::future<ProxyBuild>();
            if (g_proxyFirst.valid()) g_proxyFirst.wait(); // (it reads the levels released below; their readbacks unmap on release)
            g_proxyFirst = std::future<ProxyFirst>();
            g_proxyBuiltBoxes.clear();
            for (UINT level = 0; level < SW_PROXY_MAX_LEVELS; level++)
            {
                SoftwareProxyLevel& L = resources.swProxy[level];
                for (UINT i = 0; i < SW_PROXY_LEVEL_SLOTS; i++) { SAFE_RELEASE(L.buffers[i]); SAFE_RELEASE(L.uploads[i]); }
                SAFE_RELEASE(L.readback);
                L = SoftwareProxyLevel();
                g_proxyGeometry[level] = ProxyLevelGeometry();
            }
            for (int set = 0; set < 2; set++) for (int i = 0; i < 2; i++) { SAFE_RELEASE(resources.swProxyBVH[set][i]); SAFE_RELEASE(resources.swProxyBVHUploads[set][i]); }
            if (resources.swInstTopUpload && resources.swInstTopPtr) resources.swInstTopUpload->Unmap(0, nullptr);
            resources.swInstTopPtr = nullptr;
            SAFE_RELEASE(resources.swInstTopUpload);
            SAFE_RELEASE(resources.swInstTopInit);
            SAFE_RELEASE(resources.swInstTop);
            SAFE_RELEASE(resources.swInstNodes);
            SAFE_RELEASE(resources.swInstNodesUpload);
            SAFE_RELEASE(resources.swInstTris);
            SAFE_RELEASE(resources.swInstTrisUpload);
            resources.swInstMeshRoot.clear();
            resources.swDynamicDraws.clear();
            CleanupClusterBVH(resources);
            resources.swProxyNumLevels = 0;
            resources.swProxySet = 0;
            resources.swProxyPendingSet = -1;
            resources.swProxyState = 0;
            resources.swProxyBakeLevel = 0; resources.swProxyBakeTri = 0;
        }

        bool CreateSoftwareRayGenPSO(
            Globals& d3d,
            Resources& resources,
            const Shaders::ShaderProgram& definesFrom,
            const std::wstring& rgsFile,
            const std::wstring& rayGen,
            const std::wstring& chs,
            const std::wstring& ahs,
            const std::wstring& miss,
            UINT groupX,
            UINT groupY,
            Shaders::ShaderProgram& cs,
            ID3D12PipelineState** pso,
            const std::vector<std::pair<std::wstring, std::wstring>>& extraDefines)
        {
            cs.Release();
            ID3D12PipelineState* old = *pso;
            SAFE_RELEASE(old);
            *pso = nullptr;

            std::wstring shaders = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end()) + L"shaders/";
            std::wstring rgs = rgsFile;
            if (rgs.compare(0, shaders.size(), shaders) == 0) rgs = rgs.substr(shaders.size());

            cs.filepath = shaders + L"SoftwareRayGen.hlsl";
            cs.entryPoint = L"CS";
            cs.targetProfile = L"cs_6_6";
            for (const DxcDefine& define : definesFrom.defines)
            {
                if (std::wstring(define.Name) == L"HLSL") continue; // Shaders::Compile adds it
                Shaders::AddDefine(cs, define.Name, define.Value ? define.Value : L"");
            }
            Shaders::AddDefine(cs, L"SW_RGS_FILE", L"\"" + rgs + L"\"");
            Shaders::AddDefine(cs, L"SW_RAYGEN", rayGen);
            Shaders::AddDefine(cs, L"SW_MISS", miss);
            Shaders::AddDefine(cs, L"SW_DITHER_BLUE_NOISE", d3d.proxyBlueNoise ? L"1" : L"0");
            Shaders::AddDefine(cs, L"SW_CHS", chs);
            Shaders::AddDefine(cs, L"SW_AHS", ahs.empty() ? L"SWNoAnyHit" : ahs);
            Shaders::AddDefine(cs, L"SW_GROUP_X", std::to_wstring(groupX));
            Shaders::AddDefine(cs, L"SW_GROUP_Y", std::to_wstring(groupY));
            for (const auto& define : extraDefines) Shaders::AddDefine(cs, define.first, define.second);

            // (RTXGI_LOG_DEFINES=<file>: each compile's defines appended to it, testing)
            if (const char* defLog = getenv("RTXGI_LOG_DEFINES"))
            {
                std::wofstream f(defLog, std::ios::app);
                f << L"== " << rayGen << L" frame " << d3d.frameNumber << L"\n";
                for (const DxcDefine& define : cs.defines) f << define.Name << L"=" << (define.Value ? define.Value : L"") << L"\n";
            }
            if (!Shaders::Compile(d3d.shaderCompiler, cs, false)) return false;
            return CreateComputePSO(d3d.device, resources.rootSignature, cs, pso);
        }

        bool CreateSoftwareRayGenPSO(
            Globals& d3d,
            Resources& resources,
            const Shaders::ShaderRTPipeline& rt,
            UINT groupX,
            UINT groupY,
            Shaders::ShaderProgram& cs,
            ID3D12PipelineState** pso,
            const std::vector<std::pair<std::wstring, std::wstring>>& extraDefines)
        {
            const Shaders::ShaderRTHitGroup& group = rt.hitGroups[0];
            return CreateSoftwareRayGenPSO(d3d, resources, rt.rgs, rt.rgs.filepath, rt.rgs.entryPoint,
                group.chs.entryPoint, group.ahs.entryPoint, rt.miss.entryPoint, groupX, groupY, cs, pso, extraDefines);
        }

        // ---[ Voxel clipmap (prototype) ]---
        // The static scene as nested voxel grids around the camera for the probe rays (shaders/include/SWVoxel.hlsl),
        // one level per cascade (and past them, a level per halving of the voxel below an eighth of the spacing): 128
        // voxels a side, a voxel the cascade's probe spacing / RTXGI_SW_VOXEL_DIV. A level's window follows the camera
        // in steps of 4 voxels (a brick). A level is a ring buffer (world voxel w stored at w mod 128): when its window
        // moves only the slabs it moved into are voxelized, from the full TinyBVH's triangles (shaders/VoxelizeRGS.hlsl),
        // so moving costs the new slabs and the memory is the levels' whatever the world's size. (A game would cull its
        // instances to the slabs on the CPU and voxelize only theirs.) RTXGI_SW_VOXEL_REBUILD=1 voxelizes every level
        // whole every frame (to measure the build).
        static const UINT SWV_N = 128, SWV_B = 32, SWV_ALLOC_LEVELS = 6;
        static const UINT64 SWV_LEVEL_BYTES = static_cast<UINT64>(SWV_B) * SWV_B * SWV_B * (8 + 2 * 4 + 128) + static_cast<UINT64>(SWV_N) * SWV_N * SWV_N * (8 + 1 + 4 + 4); // (bricks, distances, Gaussians; voxels, sun visibility, splats, neighbours)
        static const UINT64 SWV_HEADER = 1024; // (SWV_HEADER_BYTES)
        static const UINT64 SWV_CELL_BYTES = static_cast<UINT64>(SW_CELL_MAX) * 64; // a level's cells' list (RTXGI_SW_VOXEL_CELLS: VoxelizeRGS.hlsl's VoxelBuildCells)
        static const UINT64 SWV_UPLOAD = SWV_HEADER + SWV_ALLOC_LEVELS * SWV_CELL_BYTES; // a frame's part of the upload buffer: the header, the levels' cells
        static const UINT64 SWV_CELLS_AT = SWV_HEADER + SWV_ALLOC_LEVELS * SWV_LEVEL_BYTES + static_cast<UINT64>(SWV_N) * SWV_N * SWV_N * 96; // (the cells' lists, after the accumulators)
        static const UINT64 SWV_LIST_LEVEL_BYTES = 8192 + 3ull * (1u << 19) * 4; // (then the voxels by slice: SWVoxel.hlsl's SWV_LIST_BASE)
        static const UINT64 SWV_BUFFER_BYTES = SWV_CELLS_AT + SWV_ALLOC_LEVELS * SWV_CELL_BYTES + SWV_ALLOC_LEVELS * SWV_LIST_LEVEL_BYTES + SWV_ALLOC_LEVELS * 256ull * 256 * 4; // (then the sun sweep's lines: VoxelizeRGS.hlsl's SWV_SUN_LINES_BASE) // (then the accumulators: SWV_ACC_BYTES)

        void UpdateSoftwareVoxels(Globals& d3d, Resources& resources, const float* spacings, UINT numLevels)
        {
            if (!resources.swVoxelPSO[0] || !resources.swVoxelPSO[1] || numLevels == 0) return;
            // A voxel the cascade's probe spacing / RTXGI_SW_VOXEL_DIV (default 16: a voxel is about the distance / 128,
            // some 8 pixels at 1080p); finer than 8 a level per halving more past the cascades, the coarsest window
            // still as wide as the coarsest cascade
            static const int voxelDiv = getenv("RTXGI_SW_VOXEL_DIV") ? (std::max)(1, atoi(getenv("RTXGI_SW_VOXEL_DIV"))) : 16;
            for (int d = voxelDiv; d > 8; d /= 2) numLevels++;
            numLevels = (std::min)(numLevels, SWV_ALLOC_LEVELS);
            // (RTXGI_SW_VOXEL_LEVELS=<n>: at most n levels, testing)
            if (const char* e = getenv("RTXGI_SW_VOXEL_LEVELS")) numLevels = (std::min)(numLevels, static_cast<UINT>((std::max)(1, atoi(e))));
            ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            bool fresh = false;
            if (!resources.swVoxels)
            {
                BufferDesc desc = { SWV_BUFFER_BYTES, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                if (!CreateBuffer(d3d, desc, &resources.swVoxels)) return;
                BufferDesc upload = { SWV_UPLOAD * MAX_FRAMES_IN_FLIGHT, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                if (!CreateBuffer(d3d, upload, &resources.swVoxelUpload)) return;
                const D3D12_RANGE none = { 0, 0 };
                if (FAILED(resources.swVoxelUpload->Map(0, &none, reinterpret_cast<void**>(&resources.swVoxelUploadPtr)))) return;
            #ifdef GFX_NAME_OBJECTS
                resources.swVoxels->SetName(L"Software RT Voxel Clipmap");
            #endif
                // Its views: the fixed register t5 (space5), and the bindless array 22 slots past the proxy's root
                CreateRawSRV(d3d, resources, resources.swVoxels, resources.swFixedSlot + 5);
                CreateRawSRV(d3d, resources, resources.swVoxels, resources.swProxyRootSlot + 22);
                fresh = true;
            }
            // (the probe rays traced the triangles a while: the clipmap is stale, built again whole)
            if (g_voxelsStale) { fresh = true; g_voxelsStale = false; }
            static const bool rebuildAll = getenv("RTXGI_SW_VOXEL_REBUILD") && atoi(getenv("RTXGI_SW_VOXEL_REBUILD")) != 0;
            bool dirty[SWV_ALLOC_LEVELS] = {};
            int before[SWV_ALLOC_LEVELS][3] = {};  // a level's window before this frame's move (what is outside it is new)
            bool anyDirty = fresh || numLevels != resources.swVoxelLevels;
            for (UINT k = 0; k < numLevels; k++)
            {
                const float size = (spacings[k] > 0.f) ? spacings[k] / static_cast<float>(voxelDiv) : (k > 0 ? 2.f * resources.swVoxelSize[k - 1] : 0.25f);
                int origin[3];
                // The window centred on the camera, its first voxel a multiple of a brick
                for (int a = 0; a < 3; a++) origin[a] = static_cast<int>(std::floor(resources.swVoxelEye[a] / size / 4.f + 0.5f)) * 4 - static_cast<int>(SWV_N / 2);
                const bool whole = fresh || rebuildAll || k >= resources.swVoxelLevels || size != resources.swVoxelSize[k];
                // (voxelized whole: a window before it far away)
                for (int a = 0; a < 3; a++) before[k][a] = whole ? origin[a] + (1 << 24) : resources.swVoxelOrigin[k][a];
                dirty[k] = whole
                    || origin[0] != resources.swVoxelOrigin[k][0] || origin[1] != resources.swVoxelOrigin[k][1] || origin[2] != resources.swVoxelOrigin[k][2];
                if (!dirty[k]) continue;
                anyDirty = true;
                resources.swVoxelSize[k] = size;
                for (int a = 0; a < 3; a++) resources.swVoxelOrigin[k][a] = origin[a];
            }
            // RTXGI_SW_VOXEL_CELLS=1: the voxels from cluster LOD's cells (VoxelizeRGS.hlsl's VoxelBuildCells), the whole
            // world's instances at rest at the cut's detail. When a snapshot changes them, the box around the cells that
            // came and went is voxelized again in every level it is in (a level's changed box, header byte 416).
            static const bool cellsMode = getenv("RTXGI_SW_VOXEL_CELLS") && atoi(getenv("RTXGI_SW_VOXEL_CELLS")) != 0;
            const bool fromCells = cellsMode && resources.swVoxelPSO[6] != nullptr;
            int changed[SWV_ALLOC_LEVELS][8] = {};  // per level: the changed box's first voxel, a pad, one past its last, a pad
            bool cellsChanged = false;
            // (the cells, kept from the snapshot that listed them: a level is voxelized from those that reach its new voxels)
            struct CellEntry { float lo[3], hi[3]; UINT triOff, tris; float rows[12]; };
            static std::vector<CellEntry> entries;
            UINT cellCounts[SWV_ALLOC_LEVELS][2] = {};  // per level: the cells listed, their triangles
            UINT8* upload = resources.swVoxelUploadPtr + SWV_UPLOAD * d3d.frameIndex;
            if (fromCells)
            {
                static std::unordered_map<UINT, std::array<float, 6>> seen; // the cells voxelized: build id, bounds
                static UINT seenEpoch = 0xFFFFFFFFu;
                const std::vector<SWClusterCell>& cells = resources.swClusterCells;
                // (a snapshot applied: a new list)
                if (resources.swClusterLiveEpoch != seenEpoch || fresh)
                {
                    seenEpoch = resources.swClusterLiveEpoch;
                    float lo[3] = { 1e30f, 1e30f, 1e30f }, hi[3] = { -1e30f, -1e30f, -1e30f };
                    const auto grow = [&](const float* l, const float* h) { for (int a = 0; a < 3; a++) { lo[a] = (std::min)(lo[a], l[a]); hi[a] = (std::max)(hi[a], h[a]); } };
                    std::unordered_map<UINT, std::array<float, 6>> now;
                    now.reserve(cells.size());
                    for (const SWClusterCell& cell : cells)
                    {
                        now[cell.id] = { cell.lo[0], cell.lo[1], cell.lo[2], cell.hi[0], cell.hi[1], cell.hi[2] };
                        if (seen.find(cell.id) == seen.end()) grow(cell.lo, cell.hi);
                    }
                    for (const auto& entry : seen) if (now.find(entry.first) == now.end()) grow(entry.second.data(), entry.second.data() + 3);
                    seen.swap(now);
                    cellsChanged = true;
                    // Each cell's triangles in the arena and its space to world, for the levels' lists below
                    entries.clear();
                    for (const SWClusterCell& cell : cells)
                    {
                        const UINT tris = cell.triCount / 3;
                        if (tris == 0 || entries.size() >= SW_CELL_MAX) continue;
                        CellEntry e;
                        memcpy(e.lo, cell.lo, sizeof(e.lo)); memcpy(e.hi, cell.hi, sizeof(e.hi));
                        e.triOff = cell.triOff; e.tris = tris;
                        // The inverse of world to the cell's space (an affine 3 x 4)
                        const float* m = cell.toCell;
                        const float c00 = m[5] * m[10] - m[6] * m[9], c01 = m[6] * m[8] - m[4] * m[10], c02 = m[4] * m[9] - m[5] * m[8];
                        const float det = m[0] * c00 + m[1] * c01 + m[2] * c02, r = (std::fabs(det) > 1e-30f) ? 1.f / det : 0.f;
                        const float inv[3][3] = {
                            { c00 * r, (m[2] * m[9] - m[1] * m[10]) * r, (m[1] * m[6] - m[2] * m[5]) * r },
                            { c01 * r, (m[0] * m[10] - m[2] * m[8]) * r, (m[2] * m[4] - m[0] * m[6]) * r },
                            { c02 * r, (m[1] * m[8] - m[0] * m[9]) * r, (m[0] * m[5] - m[1] * m[4]) * r } };
                        for (int a = 0; a < 3; a++)
                        {
                            for (int c = 0; c < 3; c++) e.rows[a * 4 + c] = inv[a][c];
                            e.rows[a * 4 + 3] = -(inv[a][0] * m[3] + inv[a][1] * m[7] + inv[a][2] * m[11]);
                        }
                        entries.push_back(e);
                    }
                    // Into each level the box is in: whole bricks, inside the window
                    if (lo[0] <= hi[0])
                        for (UINT k = 0; k < numLevels; k++)
                        {
                            const float size = resources.swVoxelSize[k];
                            bool empty = false;
                            for (int a = 0; a < 3; a++)
                            {
                                const int w0 = resources.swVoxelOrigin[k][a], w1 = w0 + static_cast<int>(SWV_N);
                                int l = static_cast<int>(std::floor(lo[a] / size)) - 1, h = static_cast<int>(std::floor(hi[a] / size)) + 2;
                                l = (std::max)(w0, l & ~3); h = (std::min)(w1, (h + 3) & ~3);
                                changed[k][a] = l; changed[k][4 + a] = h;
                                if (l >= h) empty = true;
                            }
                            if (empty) { for (int a = 0; a < 8; a++) changed[k][a] = 0; continue; }
                            if (!dirty[k]) { dirty[k] = true; for (int a = 0; a < 3; a++) before[k][a] = resources.swVoxelOrigin[k][a]; }
                            anyDirty = true;
                        }
                }
                // Per level voxelized this frame, its list: the cells that reach its new voxels (in its window, and out of
                // the window before its move or in its changed box), a voxel of margin round each
                for (UINT k = 0; k < numLevels; k++)
                {
                    if (!dirty[k]) continue;
                    const float size = resources.swVoxelSize[k];
                    UINT8* list = upload + SWV_HEADER + k * SWV_CELL_BYTES;
                    for (const CellEntry& e : entries)
                    {
                        bool inWindow = true, inBefore = true, inChanged = true;
                        for (int a = 0; a < 3; a++)
                        {
                            const int l = static_cast<int>(std::floor(e.lo[a] / size)) - 1, h = static_cast<int>(std::floor(e.hi[a] / size)) + 1;
                            const int w0 = resources.swVoxelOrigin[k][a], b0 = before[k][a];
                            if (h < w0 || l >= w0 + static_cast<int>(SWV_N)) inWindow = false;
                            if (l < b0 || h >= b0 + static_cast<int>(SWV_N)) inBefore = false;
                            if (h < changed[k][a] || l >= changed[k][4 + a]) inChanged = false;
                        }
                        if (!inWindow || (inBefore && !inChanged)) continue;
                        const UINT words[4] = { e.triOff, e.tris, cellCounts[k][1], 0u };
                        memcpy(list + cellCounts[k][0] * 64, words, 16);
                        memcpy(list + cellCounts[k][0] * 64 + 16, e.rows, 48);
                        cellCounts[k][0]++;
                        cellCounts[k][1] += e.tris;
                    }
                }
            }
            // The voxels' sun visibility (VoxelizeRGS.hlsl's VoxelInject): a rebuilt level's whole, and, round robin, an
            // eighth of one level a frame (each level brought up to date every 8 x levels frames as the sun moves).
            // RTXGI_SW_VOXEL_SUN=1: on (measured darker and no faster than each hit's own shadow ray, so off by default)
            static const bool sunBaked = getenv("RTXGI_SW_VOXEL_SUN") && atoi(getenv("RTXGI_SW_VOXEL_SUN")) != 0;
            const bool inject = sunBaked && resources.swVoxelPSO[5] != nullptr;
            UINT injectMode[SWV_ALLOC_LEVELS];
            const UINT refresh = resources.swVoxelInjectCursor % (8u * numLevels);
            for (UINT k = 0; k < SWV_ALLOC_LEVELS; k++)
                injectMode[k] = (k < numLevels && dirty[k]) ? 0xFFFFFFFFu : ((k == refresh / 8u) ? (refresh % 8u) : 0xFFFFFFFEu);
            static const bool sunFull = getenv("RTXGI_SW_VOXEL_SUN_FULL") && atoi(getenv("RTXGI_SW_VOXEL_SUN_FULL")) != 0; // (timing: every level whole every frame)
            if (sunFull) for (UINT k = 0; k < numLevels; k++) injectMode[k] = 0xFFFFFFFFu;
            if (inject) resources.swVoxelInjectCursor++;
            if (!anyDirty && !inject) return;
            if (anyDirty) resources.swVoxelLevels = numLevels;

            UINT8* header = resources.swVoxelUploadPtr + SWV_UPLOAD * d3d.frameIndex;
            if (anyDirty)
            {
                // The header: per level its window's first voxel and its voxel size, then the level count
                memset(header, 0, SWV_HEADER);
                for (UINT k = 0; k < numLevels; k++)
                {
                    memcpy(header + k * 16, resources.swVoxelOrigin[k], 12);
                    memcpy(header + k * 16 + 12, &resources.swVoxelSize[k], 4);
                }
                memcpy(header + 128, &numLevels, 4);
                for (UINT k = 0; k < numLevels; k++) memcpy(header + 256 + k * 16, before[k], 12);
            }
            memcpy(header + 384, injectMode, sizeof(injectMode));
            memcpy(header + 416, changed, sizeof(changed));

            memcpy(header + 640, cellCounts, sizeof(cellCounts));  // (per level 8 bytes, to byte 688)
            b.Transition.pResource = resources.swVoxels;
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
            cmd->ResourceBarrier(1, &b);
            // (the level origins, sizes and count: bytes 160 on are the resolve's, its occupied rows)
            if (anyDirty)
            {
                cmd->CopyBufferRegion(resources.swVoxels, 0, resources.swVoxelUpload, SWV_UPLOAD * d3d.frameIndex, 160);
                cmd->CopyBufferRegion(resources.swVoxels, 256, resources.swVoxelUpload, SWV_UPLOAD * d3d.frameIndex + 256, 128);
            }
            // (the sun visibility's parts, the changed boxes, the cells' counts; the cells' list when it changed)
            cmd->CopyBufferRegion(resources.swVoxels, 384, resources.swVoxelUpload, SWV_UPLOAD * d3d.frameIndex + 384, 688 - 384);
            for (UINT k = 0; k < numLevels; k++) if (cellCounts[k][0] > 0)
                cmd->CopyBufferRegion(resources.swVoxels, SWV_CELLS_AT + k * SWV_CELL_BYTES, resources.swVoxelUpload, SWV_UPLOAD * d3d.frameIndex + SWV_HEADER + k * SWV_CELL_BYTES, static_cast<UINT64>(cellCounts[k][0]) * 64);
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            cmd->ResourceBarrier(1, &b);

            // The moved levels voxelized again: a thread per triangle, then a thread per brick
            cmd->SetComputeRootUnorderedAccessView(resources.swVoxelCacheParamIndex, resources.swVoxels->GetGPUVirtualAddress());
            D3D12_RESOURCE_BARRIER uav = {};
            uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            uav.UAV.pResource = resources.swVoxels;
            for (UINT k = 0; k < numLevels; k++)
            {
                if (!dirty[k]) continue;
                if (fromCells) DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[6], (std::min)((std::max)(cellCounts[k][1], 1u), 65535u * 64u), 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                else DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[0], (std::max)(resources.swNumTriSlots, 1u), 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                cmd->ResourceBarrier(1, &uav);
                DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[1], SWV_B * SWV_B * SWV_B, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                // (its empty space: each brick's distance to the nearest occupied one, an axis a pass)
                for (int pass = 2; pass < 5; pass++)
                {
                    if (!resources.swVoxelPSO[pass]) break;
                    cmd->ResourceBarrier(1, &uav);
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[pass], SWV_B * SWV_B * SWV_B, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                }
                // (each voxel's neighbours: splat edges, occlusion; then each brick's 3D Gaussian, from the splats)
                static const bool neighbours = (getenv("RTXGI_SW_VOXEL_EDGES") && atoi(getenv("RTXGI_SW_VOXEL_EDGES")) != 0) || (getenv("RTXGI_SW_VOXEL_OCC") && atoi(getenv("RTXGI_SW_VOXEL_OCC")) != 0);
                static const bool brickGauss = getenv("RTXGI_SW_VOXEL_BGAUSS") && atoi(getenv("RTXGI_SW_VOXEL_BGAUSS")) != 0;
                if (neighbours && resources.swVoxelPSO[8])
                {
                    cmd->ResourceBarrier(1, &uav);
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[8], SWV_B * SWV_B * SWV_B, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                }
                if (brickGauss && resources.swVoxelPSO[7])
                {
                    cmd->ResourceBarrier(1, &uav);
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[7], SWV_B * SWV_B * SWV_B, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                }
                // (RTXGI_SW_VOXEL_SWEEP: the level's voxels by slice per axis, the sparse sweep's: VoxelizeRGS.hlsl's VoxelList*)
                static const bool sweepLists = getenv("RTXGI_SW_VOXEL_SWEEP") && atoi(getenv("RTXGI_SW_VOXEL_SWEEP")) != 0;
                if (sweepLists && resources.swVoxelPSO[12])
                {
                    const UINT counts[4] = { 2048, SWV_B * SWV_B * SWV_B, 3, SWV_B * SWV_B * SWV_B };
                    for (int pass = 0; pass < 4; pass++)
                    {
                        cmd->ResourceBarrier(1, &uav);
                        DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[9 + pass], counts[pass], 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                    }
                }
                cmd->ResourceBarrier(1, &uav);
                resources.swVoxelBuilds++;
            }
            // (after every build: a voxel's shadow ray goes out through the coarser levels)
            // (RTXGI_SW_VOXEL_SUN_SWEEP=1: every level's whole each frame by line sweep instead, coarsest first: VoxelSunSweep)
            static const bool sunSweep = getenv("RTXGI_SW_VOXEL_SUN_SWEEP") && atoi(getenv("RTXGI_SW_VOXEL_SUN_SWEEP")) != 0;
            if (inject && sunSweep && resources.swVoxelPSO[14])
            {
                const UINT words = SWV_N * SWV_N * SWV_N / 4;
                for (UINT k = numLevels; k-- > 0;)
                {
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[13], words, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                    cmd->ResourceBarrier(1, &uav);
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[14], 65536, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                    cmd->ResourceBarrier(1, &uav);
                }
            }
            else if (inject)
            {
                const UINT words = SWV_N * SWV_N * SWV_N / 4;
                for (UINT k = 0; k < numLevels; k++)
                {
                    if (injectMode[k] == 0xFFFFFFFEu) continue;
                    DispatchSoftwareRays(d3d, resources, resources.swVoxelPSO[5], injectMode[k] == 0xFFFFFFFFu ? words : words / 8, 1, 1, 64, 1, SWPackNodes(resources.swNodesIndex, k));
                }
                cmd->ResourceBarrier(1, &uav);
            }
            b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            cmd->ResourceBarrier(1, &b);
        }

        void DispatchSoftwareRays(Globals& d3d, Resources& resources, ID3D12PipelineState* pso, UINT width, UINT height, UINT depth, UINT groupX, UINT groupY, UINT nodesIndex)
        {
            const UINT consts[4] = { width, height, depth, (nodesIndex == 0xFFFFFFFFu) ? resources.swNodesIndex : nodesIndex };
            d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(resources.swRootParamIndex, 4, consts, 0);
            d3d.cmdList[d3d.frameIndex]->SetPipelineState(pso);
            d3d.cmdList[d3d.frameIndex]->Dispatch(DivRoundUp(width, groupX), DivRoundUp(height, groupY), depth);
        }
    }
}
