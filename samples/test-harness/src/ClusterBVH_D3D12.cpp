/*
* Cluster LOD ray tracing for the software tracer: one BVH over a level-of-detail cut of the static instances'
* clusters, rebuilt on a worker thread as the camera moves, for large scenes.
*
* At load (CreateClusterBVH): each mesh primitive is split into a cluster LOD DAG by meshoptimizer's clusterlod
* (thirdparty/meshoptimizer/demo/clusterlod.h, MIT): clusters of up to 128 triangles, simplified level by level,
* each knowing the error of the coarser clusters that replace it and of the finer ones it replaces. The CPU keeps
* every cluster's triangles in its mesh's object space.
*
* A cluster is in the cut when its error, projected by its distance from the camera, is over the threshold while
* the finer clusters' it replaces is not (no cracks). UpdateClusterSingleBVH builds one world space CWBVH8 (TinyBVH)
* over the cut's triangles (SoftwareRayGen.hlsl, SW_CLUSTER_FLAT). Moving instances trace BLASes over uniform cuts
* of their mesh's DAG, one picked per instance by its distance every frame (UpdateSoftwareInstances).
*/

#include "Graphics.h"
#include "../../../thirdparty/tinybvh/tiny_bvh.h"
#include "../../../thirdparty/meshoptimizer/src/meshoptimizer.h"
#define CLUSTERLOD_IMPLEMENTATION
#include "../../../thirdparty/meshoptimizer/demo/clusterlod.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <cstdlib>
#include <array>
#include <atomic>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <future>
#include <vector>

namespace Graphics
{
    namespace D3D12
    {
        static float CBAsFloat(UINT u) { float f; memcpy(&f, &u, sizeof(f)); return f; }
        static UINT CBAsUint(float f) { UINT u; memcpy(&u, &f, sizeof(u)); return u; }

        // A cluster record (96 bytes; shaders/DebugViewRGS.hlsl reads its level)
        struct ClusterRecord
        {
            float groupSphere[4];   // the coarser clusters' bounds (this cluster's group, simplified)
            float groupError;       // their error; 1e30 when nothing coarser exists
            float refinedSphere[4]; // the finer clusters' bounds (the group this cluster came from, simplified)
            float refinedError;     // their error; -1 for original geometry
            float lo[3];
            float hi[3];
            UINT  root;             // unused
            UINT  geometry;         // its first triangle's mesh primitive, | SW_GEOMETRY_OPAQUE (a triangle has its own)
            UINT  mesh;
            UINT  level;            // its LOD level (0: the original triangles), for the debug view
            UINT  pad[4];
        };
        static_assert(sizeof(ClusterRecord) == 96, "the cluster record's size in DebugViewRGS.hlsl");

        static const UINT CLUSTER_GEOMETRY_OPAQUE = 0x80000000u;
        static const UINT CLUSTER_GEOMETRY_MIRRORED = 0x40000000u;

        // ---[ The static scene's cut, in cells (UpdateClusterSingleBVH) ]---
        // The CPU keeps every cluster's triangles in object space and the instances that stay put. Worker threads
        // select the cut for the camera (leaving out instances too small to matter from there), split it over a world
        // grid by each cluster's centre, and build a world space CWBVH8 for every cell whose part of the cut is not
        // the one it was last built from. The frame copies those into an arena and lists every cell in the top level
        // (UpdateSoftwareInstances) at once: a snapshot, so neighbouring cells never hold different cuts of one
        // mesh. One snapshot is in flight at a time, a new one starting as soon as the camera has moved: the cut
        // trails the camera by a snapshot (the cells near the camera, mostly) and a frame.
        struct ClusterStaticInstance
        {
            UINT  instance;
            float m[3][4];
            float scale;
            bool  mirrored;
            UINT  firstCluster, count;
            float lo[3], hi[3];     // world bounds
            float radius;
            bool  emissive;         // never culled for its size
            bool  active;           // present and at rest: in the cut
            bool  hasBlas;          // its mesh has BLASes: while the cells do not hold it as it is, it is traced as an instance
            UINT  version;          // Scenes::MeshInstance::version when gathered
        };
        struct ClusterCPU
        {
            std::vector<ClusterRecord> records;
            std::vector<UINT> clusterFirstTri, clusterTris; // its tris (cluster tri indices run on)
            std::vector<float> triPositions;                // 9 per cluster tri, object space
            std::vector<UINT> triGeometry;                  // primitive | CLUSTER_GEOMETRY_OPAQUE
            std::vector<UINT> meshFirst, meshCount;         // a mesh's clusters
            std::vector<bool> meshEmissive;
            bool ready = false;
        };
        static ClusterCPU g_clusterCPU;
        // The instances at rest, by scene instance (UpdateClusterStatics, on the frame thread). A snapshot's build
        // works on the copy it was started with.
        typedef std::vector<ClusterStaticInstance> ClusterStatics;
        static std::shared_ptr<ClusterStatics> g_clusterStatics = std::make_shared<ClusterStatics>(); // (a snapshot in flight shares it: copied before it is changed)
        static std::ofstream* g_clusterLog = nullptr;
        static UINT g_clusterJumpFrame = ~0u;       // a camera jump's frame, until a snapshot started since is applied (~0u: none)
        static UINT g_clusterApplyCount = 0;
        static std::vector<UINT> g_clusterWorkerCulled; // the snapshot worker's alone: per instance, its version + 1 if the last snapshot culled it
        static std::vector<UINT> g_clusterCulledMark;   // the frame thread's: the same per instance, as of the snapshots applied
        static bool g_clusterCullResync = true;         // the next snapshot lists every culled instance (a snapshot was lost, or the scene is new)
        static bool g_clusterStaticsDirty = false;   // changed since the last snapshot was started
        static uint32_t g_clusterStaticsEpoch = 0xFFFFFFFFu;

        struct ClusterCellBuild
        {
            std::vector<std::pair<UINT, UINT>> members; // its instances, each with the version it was built at
            uint64_t cutHash = 0, urgentHash = 0, lazyHash = 0;
            uint64_t key = 0;
            bool removed = false;
            std::vector<tinybvh::bvhvec4> nodes, tris;
            float lo[3] = {}, hi[3] = {};
            float toCell[12] = { 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f }; // world to the BVH's space
            UINT numTris = 0, clusters = 0;
        };
        struct ClusterSnapshot
        {
            std::vector<ClusterCellBuild> cells; // those to replace or remove
            UINT clusters = 0, cellCount = 0, culled = 0;
            uint64_t levelSum = 0; // over the cut's clusters, for the log's mean level
            // The instances whose culling for size changed since the snapshot before: (instance, its version + 1 when it
            // is now culled; 0 when no longer). cullFull: every culled one is listed (the earlier marks are void).
            std::vector<std::pair<UINT, UINT>> cullChanges;
            bool cullFull = false;
            UINT budgetCulled = 0; // instances culled for the cut to fit the arena
            UINT splits = 0;   // grid cells split for holding too much of the cut (ClusterCellKey)
            UINT deferred = 0; // cells left as they are for now, though an instance in them changed (they were built too recently)
            double ms = 0.0, selectMs = 0.0;
        };
        struct ClusterCellLive
        {
            UINT id = 0;                 // of this build of the cell: what its instances' live words name (0: none)
            UINT builtFrame = 0;
            std::vector<UINT> members;   // its instances
            uint64_t cutHash = 0, urgentHash = 0, lazyHash = 0;
            UINT nodeOff = 0, nodeCount = 0, triOff = 0, triCount = 0; // in the arena: nodes, float4s
            float lo[3] = {}, hi[3] = {};
            float toCell[12] = {};
            UINT numTris = 0, clusters = 0;
        };
        // First fit over a sorted free list
        struct ClusterArena
        {
            std::vector<std::pair<UINT, UINT>> free; // (offset, size)
            UINT capacity = 0, used = 0;
            void Reset(UINT size) { capacity = size; used = 0; free.assign(1, { 0u, size }); }
            bool Alloc(UINT size, UINT& offset)
            {
                for (size_t i = 0; i < free.size(); i++)
                {
                    if (free[i].second < size) continue;
                    offset = free[i].first;
                    free[i].first += size; free[i].second -= size;
                    if (free[i].second == 0) free.erase(free.begin() + i);
                    used += size;
                    return true;
                }
                return false;
            }
            void Free(UINT offset, UINT size)
            {
                if (size == 0) return;
                size_t i = 0;
                while (i < free.size() && free[i].first < offset) i++;
                free.insert(free.begin() + i, { offset, size });
                if (i + 1 < free.size() && free[i].first + free[i].second == free[i + 1].first) { free[i].second += free[i + 1].second; free.erase(free.begin() + i + 1); }
                if (i > 0 && free[i - 1].first + free[i - 1].second == free[i].first) { free[i - 1].second += free[i].second; free.erase(free.begin() + i); }
                used -= size;
            }
        };
        static std::future<ClusterSnapshot> g_clusterFlatBuild;
        static std::unordered_map<uint64_t, ClusterCellLive> g_clusterCells;
        static ClusterArena g_clusterArena[2];                     // nodes, triangle float4s
        static std::vector<std::array<UINT, 4>> g_clusterFreeLater; // ranges of cells replaced by the last snapshot: free once the next one is copied
        // The snapshots' upload buffers, kept mapped and reused once the GPU is past the frame that last copied from one:
        // making one for each snapshot (a committed resource, a fresh mapping) cost the frame thread a millisecond or two
        struct ClusterUpload { ID3D12Resource* buffer = nullptr; UINT64 size = 0; UINT8* ptr = nullptr; UINT frame = 0; };
        static std::vector<ClusterUpload> g_clusterUploads;
        static float g_clusterFlatCamera[3] = { 1e30f, 1e30f, 1e30f };
        static float g_clusterFlatThreshold = -1.f, g_clusterFlatCull = -1.f;
        static float g_clusterCellSize = 16.f;
        static UINT g_clusterBuildId = 0;          // the last cell build's id
        static UINT g_clusterLaunchFrame = 0;      // when the last snapshot was started
        static std::vector<tinybvh::bvhvec4> g_clusterLodPending[2]; // the moving instances' LOD BLASes (nodes, triangles) until they are in the arena
        static UINT g_clusterLodOffsets[2] = {};

        static void GatherClusterStatic(const Resources& resources, const Scenes::Scene& scene, UINT i, ClusterStaticInstance& si)
        {
            const Scenes::MeshInstance& instance = scene.instances[i];
            const UINT m = instance.meshIndex;
            si = {};
            si.instance = i;
            si.version = instance.version;
            si.hasBlas = SWCanInstance(resources, instance);
            si.active = i < SW_LIVE_MAX && (!instance.moving || !si.hasBlas) && instance.present && g_clusterCPU.meshCount[m] > 0;
            if (!si.active) return;
            memcpy(si.m, instance.transform, sizeof(si.m));
            float scale = 0.f;
            for (int c = 0; c < 3; c++) scale = (std::max)(scale, std::sqrt(si.m[0][c] * si.m[0][c] + si.m[1][c] * si.m[1][c] + si.m[2][c] * si.m[2][c]));
            si.scale = scale;
            const float (*t)[4] = si.m;
            const float det = t[0][0] * (t[1][1] * t[2][2] - t[1][2] * t[2][1]) - t[0][1] * (t[1][0] * t[2][2] - t[1][2] * t[2][0]) + t[0][2] * (t[1][0] * t[2][1] - t[1][1] * t[2][0]);
            si.mirrored = det < 0.f;
            si.firstCluster = g_clusterCPU.meshFirst[m];
            si.count = g_clusterCPU.meshCount[m];
            const Scenes::Mesh& mesh = scene.meshes[m];
            for (int a = 0; a < 3; a++) { si.lo[a] = 1e30f; si.hi[a] = -1e30f; }
            for (int corner = 0; corner < 8; corner++)
            {
                const float p[3] = { (corner & 1) ? mesh.boundingBox.max.x : mesh.boundingBox.min.x,
                                     (corner & 2) ? mesh.boundingBox.max.y : mesh.boundingBox.min.y,
                                     (corner & 4) ? mesh.boundingBox.max.z : mesh.boundingBox.min.z };
                for (int a = 0; a < 3; a++)
                {
                    const float w = t[a][0] * p[0] + t[a][1] * p[1] + t[a][2] * p[2] + t[a][3];
                    si.lo[a] = (std::min)(si.lo[a], w); si.hi[a] = (std::max)(si.hi[a], w);
                }
            }
            float r2 = 0.f;
            for (int a = 0; a < 3; a++) r2 += 0.25f * (si.hi[a] - si.lo[a]) * (si.hi[a] - si.lo[a]);
            si.radius = std::sqrt(r2);
            si.emissive = g_clusterCPU.meshEmissive[m];
        }

        // Every frame: when an instance came to rest, started to move, was streamed in or out (Scenes::Scene::staticEpoch),
        // the instances the next snapshot's cut is taken over
        void UpdateClusterStatics(Resources& resources, const Scenes::Scene& scene)
        {
            if (!g_clusterCPU.ready || (g_clusterStaticsEpoch == scene.staticEpoch && g_clusterStatics->size() == scene.instances.size())) return;
            if (g_clusterStatics.use_count() > 1) g_clusterStatics = std::make_shared<ClusterStatics>(*g_clusterStatics); // a snapshot in flight reads the old one
            ClusterStatics& statics = *g_clusterStatics;
            const bool all = statics.size() != scene.instances.size();
            if (all) statics.resize(scene.instances.size());
            if (resources.swClusterInstLive.size() < 2 * scene.instances.size()) resources.swClusterInstLive.resize(2 * scene.instances.size(), 0u); // (it only grows: a snapshot in flight names instances by index)
            for (UINT i = 0; i < static_cast<UINT>(scene.instances.size()); i++)
            {
                const Scenes::MeshInstance& instance = scene.instances[i];
                if (!all && statics[i].version == instance.version) continue;
                GatherClusterStatic(resources, scene, i, statics[i]);
            }
            resources.swLiveOmitted = scene.instances.size() > SW_LIVE_MAX ? static_cast<UINT>(scene.instances.size() - SW_LIVE_MAX) : 0u;
            g_clusterStaticsEpoch = scene.staticEpoch;
            g_clusterStaticsDirty = true;
        }

        bool CreateClusterBVH(Globals& d3d, Resources& resources, const Scenes::Scene& scene, std::ofstream& log)
        {
            const auto start = std::chrono::high_resolution_clock::now();
            if (g_clusterFlatBuild.valid()) g_clusterFlatBuild.wait(); // it reads g_clusterCPU
            g_clusterFlatBuild = std::future<ClusterSnapshot>();
            g_clusterCPU = ClusterCPU();
            g_clusterCells.clear();
            g_clusterFreeLater.clear();
            resources.swClusterCells.clear();
            g_clusterFlatThreshold = -1.f;
            std::vector<tinybvh::bvhvec4> nodes, tris;
            std::vector<UINT> triIndices;     // 3 vertex indices per triangle, into its primitive's vertices
            std::vector<ClusterRecord> records;
            std::vector<UINT> meshFirst(scene.meshes.size(), 0), meshCount(scene.meshes.size(), 0);
            UINT levels = 0;

            for (UINT meshIndex = 0; meshIndex < static_cast<UINT>(scene.meshes.size()); meshIndex++)
            {
                const Scenes::Mesh& mesh = scene.meshes[meshIndex];
                meshFirst[meshIndex] = static_cast<UINT>(records.size());

                // The DAG's input: a primitive at a time, or (clusterMergePrimitives) the mesh's primitives together, as
                // Nanite does: then its coarse levels cross materials, and a distant mesh comes down to a few clusters.
                // Vertices run on across primitives; a triangle belongs to its first vertex's primitive (one the sloppy
                // fallback made across primitives takes that vertex's attributes for all three).
                std::vector<std::vector<UINT>> parts;
                for (UINT g = 0; g < static_cast<UINT>(mesh.primitives.size()); g++)
                {
                    if (mesh.primitives[g].indices.size() < 3) continue;
                    if (d3d.clusterMergePrimitives && !parts.empty()) parts.back().push_back(g);
                    else parts.push_back({ g });
                }
                for (const std::vector<UINT>& part : parts)
                {
                    std::vector<float> positions;
                    std::vector<UINT> indices, vertexBase, vertexPrimitive;
                    for (UINT g : part)
                    {
                        const Scenes::MeshPrimitive& primitive = mesh.primitives[g];
                        const UINT base = static_cast<UINT>(positions.size() / 3);
                        vertexBase.push_back(base);
                        for (size_t v = 0; v < primitive.vertices.size(); v++)
                        {
                            positions.insert(positions.end(), { primitive.vertices[v].position.x, primitive.vertices[v].position.y, primitive.vertices[v].position.z });
                            vertexPrimitive.push_back(static_cast<UINT>(vertexBase.size() - 1));
                        }
                        for (UINT index : primitive.indices) indices.push_back(base + index);
                    }
                    clodConfig config = clodDefaultConfigRT(d3d.clusterTriangles);
                    clodMesh input = {};
                    input.indices = indices.data();
                    input.index_count = indices.size();
                    input.vertex_count = positions.size() / 3;
                    input.vertex_positions = positions.data();
                    input.vertex_positions_stride = sizeof(float) * 3;

                    std::vector<clodBounds> groupSimplified; // by group id, for the clusters' refined bounds
                    clodBuild(config, input, [&](clodGroup group, const clodCluster* clusters, size_t count) -> int
                    {
                        levels = (std::max)(levels, static_cast<UINT>(group.depth + 1));
                        for (size_t c = 0; c < count; c++)
                        {
                            const clodCluster& cluster = clusters[c];
                            const UINT numTris = static_cast<UINT>(cluster.index_count / 3);
                            if (numTris == 0) continue;
                            ClusterRecord r = {};
                            for (int a = 0; a < 3; a++) r.groupSphere[a] = group.simplified.center[a];
                            r.groupSphere[3] = group.simplified.radius;
                            r.groupError = (group.simplified.error >= 1e30f || std::isinf(group.simplified.error)) ? 1e30f : group.simplified.error;
                            if (cluster.refined >= 0)
                            {
                                const clodBounds& b = groupSimplified[cluster.refined];
                                for (int a = 0; a < 3; a++) r.refinedSphere[a] = b.center[a];
                                r.refinedSphere[3] = b.radius;
                                r.refinedError = b.error;
                            }
                            else
                            {
                                for (int a = 0; a < 3; a++) r.refinedSphere[a] = cluster.bounds.center[a];
                                r.refinedSphere[3] = cluster.bounds.radius;
                                r.refinedError = -1.f;
                            }

                            // Its triangles
                            std::vector<tinybvh::bvhvec4> p;
                            std::vector<UINT> ids, geometries;
                            for (int a = 0; a < 3; a++) { r.lo[a] = 1e30f; r.hi[a] = -1e30f; }
                            for (UINT t = 0; t < numTris; t++)
                            {
                                const UINT owner = vertexPrimitive[cluster.indices[t * 3]];
                                const UINT g = part[owner];
                                for (int k = 0; k < 3; k++)
                                {
                                    const UINT v = cluster.indices[t * 3 + k];
                                    const float* q = &positions[v * 3];
                                    p.emplace_back(q[0], q[1], q[2], 0.f);
                                    for (int a = 0; a < 3; a++) { r.lo[a] = (std::min)(r.lo[a], q[a]); r.hi[a] = (std::max)(r.hi[a], q[a]); }
                                    const UINT attributes = (vertexPrimitive[v] == owner) ? v : cluster.indices[t * 3];
                                    triIndices.push_back(attributes - vertexBase[owner]);
                                }
                                ids.push_back(static_cast<UINT>(triIndices.size() / 3 - 1));
                                geometries.push_back(g | (mesh.primitives[g].opaque ? CLUSTER_GEOMETRY_OPAQUE : 0u));
                                for (int k = 0; k < 3; k++) g_clusterCPU.triPositions.insert(g_clusterCPU.triPositions.end(), { p[t * 3 + k].x, p[t * 3 + k].y, p[t * 3 + k].z });
                                g_clusterCPU.triGeometry.push_back(geometries.back());
                            }
                            g_clusterCPU.clusterFirstTri.push_back(ids[0]);
                            g_clusterCPU.clusterTris.push_back(numTris);
                            r.geometry = geometries[0];
                            r.mesh = meshIndex;
                            r.level = static_cast<UINT>(group.depth);
                            records.push_back(r);
                        }
                        groupSimplified.push_back(group.simplified);
                        return static_cast<int>(groupSimplified.size() - 1);
                    });
                }
                meshCount[meshIndex] = static_cast<UINT>(records.size()) - meshFirst[meshIndex];
            }

            // Moving instances: per mesh, BLASes over uniform cuts of its DAG (every cluster whose coarser group's error
            // is over e and whose own is not), from the original triangles (e = 0) up to its coarsest clusters. An
            // instance takes the coarsest one its distance allows, every frame (UpdateSoftwareInstances): no BVH is
            // built at run time, whatever moves. Triangles as the clusters' own: (cluster, primitive | flags, cluster tri).
            resources.swClusterLodErrors.assign(scene.meshes.size(), {});
            resources.swClusterLodRoots.assign(scene.meshes.size(), {});
            resources.swClusterLodTris.assign(scene.meshes.size(), {});
            for (UINT i = 0; i < static_cast<UINT>(scene.instances.size()); i++)
            {
                const UINT m = scene.instances[i].meshIndex;
                // For the meshes something moves, and for every small mesh (anything may move it later, and until a
                // cell holds a reference that has just appeared it is traced as an instance)
                if (!scene.instances[i].dynamic || meshCount[m] == 0 || !resources.swClusterLodRoots[m].empty()) continue;
                if (scene.instances[i].motionPeriod <= 0.f && meshCount[m] > d3d.clusterInstanceMaxClusters) continue;
                float emin = 1e30f, emax = 0.f;
                for (UINT c = meshFirst[m]; c < meshFirst[m] + meshCount[m]; c++)
                {
                    const float e = records[c].groupError;
                    if (e > 0.f && e < 1e29f) { emin = (std::min)(emin, e); emax = (std::max)(emax, e); }
                }
                const int steps = 12;
                size_t lastCount = 0;
                for (int k = 0; k < steps; k++)
                {
                    const float e = (k == 0 || emax <= 0.f) ? 0.f : emin * std::pow(emax / emin, static_cast<float>(k - 1) / static_cast<float>(steps - 2)) * 1.0001f;
                    std::vector<tinybvh::bvhvec4> p;
                    std::vector<UINT> ids;
                    size_t count = 0;
                    for (UINT c = meshFirst[m]; c < meshFirst[m] + meshCount[m]; c++)
                    {
                        const ClusterRecord& r = records[c];
                        if (!((r.groupError >= 1e29f || r.groupError > e) && (r.refinedError < 0.f || r.refinedError <= e))) continue;
                        count++;
                        for (UINT t = g_clusterCPU.clusterFirstTri[c]; t < g_clusterCPU.clusterFirstTri[c] + g_clusterCPU.clusterTris[c]; t++)
                        {
                            const float* q = &g_clusterCPU.triPositions[t * 9];
                            for (int v = 0; v < 3; v++) p.emplace_back(q[v * 3], q[v * 3 + 1], q[v * 3 + 2], 0.f);
                            ids.insert(ids.end(), { c, g_clusterCPU.triGeometry[t], t });
                        }
                    }
                    if (count == lastCount || ids.empty()) { if (k > 0 && emax <= 0.f) break; continue; }
                    lastCount = count;
                    if (ids.size() == 3) { for (int v = 0; v < 3; v++) p.push_back(p[v]); ids.insert(ids.end(), { ids[0], ids[1], ids[2] }); }
                    tinybvh::BVH8_CWBVH tree;
                    tree.BuildHQ(p.data(), static_cast<UINT>(ids.size() / 3));
                    const UINT nodeBase = static_cast<UINT>(nodes.size() / 5), triBase = static_cast<UINT>(tris.size());
                    for (uint32_t t = 0; t < tree.usedTriBlocks; t += 3)
                    {
                        const UINT id = CBAsUint(tree.bvh8Tris[t + 2].w);
                        tree.bvh8Tris[t + 0].w = CBAsFloat(ids[id * 3 + 0]);
                        tree.bvh8Tris[t + 1].w = CBAsFloat(ids[id * 3 + 1]);
                        tree.bvh8Tris[t + 2].w = CBAsFloat(ids[id * 3 + 2]);
                    }
                    for (uint32_t n = 0; n + 4 < tree.usedBlocks; n += 5)
                    {
                        tinybvh::bvhvec4& n1 = tree.bvh8Data[n + 1];
                        n1.x = CBAsFloat(CBAsUint(n1.x) + nodeBase);
                        n1.y = CBAsFloat(CBAsUint(n1.y) + triBase);
                    }
                    nodes.insert(nodes.end(), tree.bvh8Data, tree.bvh8Data + tree.usedBlocks);
                    tris.insert(tris.end(), tree.bvh8Tris, tree.bvh8Tris + tree.usedTriBlocks);
                    resources.swClusterLodErrors[m].push_back(e);
                    resources.swClusterLodRoots[m].push_back(nodeBase);
                    resources.swClusterLodTris[m].push_back(static_cast<UINT>(ids.size() / 3));
                }
                log << "\n  Cluster LOD BLASes for moving mesh " << m << ": ";
                for (size_t k = 0; k < resources.swClusterLodRoots[m].size(); k++)
                    log << (k ? ", " : "") << resources.swClusterLodTris[m][k] << " triangles at error " << resources.swClusterLodErrors[m][k];
            }

            // The (instance, cluster) pairs
            UINT pairs = 0;
            for (UINT i = 0; i < static_cast<UINT>(scene.instances.size()); i++) pairs += meshCount[scene.instances[i].meshIndex];
            if (records.empty() || pairs == 0) { log << "\n  Cluster BVH: no clusters"; return true; }

            // For the cut's cells: the records. The instances at rest are gathered every frame they change (UpdateClusterStatics).
            g_clusterCPU.records = records;
            g_clusterCPU.meshFirst = meshFirst; g_clusterCPU.meshCount = meshCount;
            g_clusterCPU.meshEmissive.assign(scene.meshes.size(), false);
            for (size_t m = 0; m < scene.meshes.size(); m++)
                for (const Scenes::MeshPrimitive& mp : scene.meshes[m].primitives)
                {
                    if (mp.material < 0) continue;
                    const auto& mat = scene.materials[mp.material].data;
                    if (mat.emissiveTexIdx >= 0 || mat.emissiveColor.x + mat.emissiveColor.y + mat.emissiveColor.z > 0.f) g_clusterCPU.meshEmissive[m] = true;
                }
            g_clusterStatics = std::make_shared<ClusterStatics>();
            resources.swClusterInstLive.clear(); // (no cell build of an earlier scene holds anything)
            resources.swClusterLiveEpoch++;
            g_clusterCullResync = true;
            g_clusterCulledMark.clear();
            g_clusterLog = &log;
            g_clusterStaticsEpoch = 0xFFFFFFFFu;
            g_clusterCPU.ready = true;
            UpdateClusterStatics(resources, scene);

            g_clusterCellSize = (std::max)(d3d.clusterCellSize, 0.5f);
            std::vector<UINT> triCluster(triIndices.size() / 3, 0u);
            for (UINT c = 0; c < static_cast<UINT>(records.size()); c++)
                for (UINT t = 0; t < g_clusterCPU.clusterTris[c]; t++) triCluster[g_clusterCPU.clusterFirstTri[c] + t] = c;

            // The moving instances' LOD BLASes go in the cells' arena (below), so that one pair of buffers holds every
            // BVH a ray walks. These two slots keep an empty tree.
            g_clusterLodPending[0] = std::move(nodes); g_clusterLodPending[1] = std::move(tris);
            nodes.clear(); tris.clear();
            if (nodes.empty()) nodes.assign(5, tinybvh::bvhvec4(0.f, 0.f, 0.f, 0.f));
            if (tris.empty()) tris.assign(3, tinybvh::bvhvec4(0.f, 0.f, 0.f, 0.f));
            const UINT slot = resources.swProxyRootSlot + SW_CLUSTER_SLOT;
            if (!CreateRawBuffer(d3d, resources, nodes.data(), static_cast<UINT>(nodes.size() * 16), slot + 0, &resources.swClusterBuffers[0], &resources.swClusterUploads[0])) return false;
            if (!CreateRawBuffer(d3d, resources, tris.data(), static_cast<UINT>(tris.size() * 16), slot + 1, &resources.swClusterBuffers[1], &resources.swClusterUploads[1])) return false;
            if (!CreateRawBuffer(d3d, resources, triIndices.data(), static_cast<UINT>(triIndices.size() * 4), slot + 2, &resources.swClusterBuffers[2], &resources.swClusterUploads[2])) return false;
            if (!CreateRawBuffer(d3d, resources, records.data(), static_cast<UINT>(records.size() * sizeof(ClusterRecord)), slot + 3, &resources.swClusterBuffers[3], &resources.swClusterUploads[3])) return false;
            if (!CreateRawBuffer(d3d, resources, triCluster.data(), static_cast<UINT>(triCluster.size() * 4), resources.swProxyRootSlot + SW_CLUSTER_FLAT_SLOT + 4,
                &resources.swClusterTriCluster, &resources.swClusterTriClusterUpload)) return false;
            // The baked attributes (ClusterBakeRGS.hlsl), 32 bytes per cluster triangle: its corners' albedo and coverage and
            // their emissive (written by the bake), and the corners' normals (object space, octahedral 16 bit, written here).
            // The bake works per shared vertex, so after them the buffer holds its inputs: the vertex count, each triangle's
            // (mesh, primitive, area) and, per vertex, the triangle corners that share it (a CSR list). A vertex is shared by
            // the corners at the same position of the same material primitive at the same LOD level: its colour blends
            // across triangles like a vertex colour, and never bleeds across materials or LOD levels.
            {
                const UINT numTris = static_cast<UINT>(triIndices.size() / 3);
                std::vector<UINT> cornerVertex(static_cast<size_t>(numTris) * 3);
                // Keyed by position, not by the mesh's vertex index: a vertex the mesh splits at a UV seam (or a hard
                // normal edge) is one point of the surface, and its colour is one too (the normals stay the mesh's own)
                struct VertexKey
                {
                    UINT mesh, primitive, level, p[3];
                    bool operator==(const VertexKey& o) const { return mesh == o.mesh && primitive == o.primitive && level == o.level && p[0] == o.p[0] && p[1] == o.p[1] && p[2] == o.p[2]; }
                };
                struct VertexKeyHash
                {
                    size_t operator()(const VertexKey& k) const
                    {
                        uint64_t h = 1469598103934665603ull;
                        for (UINT w : { k.mesh, k.primitive, k.level, k.p[0], k.p[1], k.p[2] }) h = (h ^ w) * 1099511628211ull;
                        return static_cast<size_t>(h);
                    }
                };
                std::unordered_map<VertexKey, UINT, VertexKeyHash> vertexIds;
                vertexIds.reserve(static_cast<size_t>(numTris) * 2);
                for (UINT t = 0; t < numTris; t++)
                {
                    VertexKey key = { records[triCluster[t]].mesh, g_clusterCPU.triGeometry[t] & 0x3FFFFFFFu, records[triCluster[t]].level, {} };
                    for (int k = 0; k < 3; k++)
                    {
                        const float* q = &g_clusterCPU.triPositions[(static_cast<size_t>(t) * 3 + k) * 3];
                        for (int a = 0; a < 3; a++) key.p[a] = CBAsUint(q[a] + 0.f); // (+0: -0 and 0 alike)
                        cornerVertex[t * 3 + k] = vertexIds.emplace(key, static_cast<UINT>(vertexIds.size())).first->second;
                    }
                }
                const UINT numVerts = static_cast<UINT>(vertexIds.size());
                const size_t inputs = static_cast<size_t>(numTris) * 8;                      // header: the vertex count
                const size_t keys = inputs + 4;                                               // per triangle: mesh, primitive, area
                const size_t starts = keys + static_cast<size_t>(numTris) * 3;               // per vertex: its first corner in the list, and one past the last
                const size_t corners = starts + numVerts + 1;                                 // the corners (triangle * 3 + k), by vertex
                std::vector<UINT> attr(corners + static_cast<size_t>(numTris) * 3 + 16, 0u);
                attr[inputs] = numVerts;
                for (UINT c = 0; c < numTris * 3; c++) attr[starts + cornerVertex[c] + 1]++;
                for (UINT v = 0; v < numVerts; v++) attr[starts + v + 1] += attr[starts + v];
                {
                    std::vector<UINT> fill(attr.begin() + starts, attr.begin() + starts + numVerts);
                    for (UINT c = 0; c < numTris * 3; c++) attr[corners + fill[cornerVertex[c]]++] = c;
                }
                for (UINT t = 0; t < numTris; t++)
                {
                    const float* q = &g_clusterCPU.triPositions[static_cast<size_t>(t) * 9];
                    const float e1[3] = { q[3] - q[0], q[4] - q[1], q[5] - q[2] }, e2[3] = { q[6] - q[0], q[7] - q[1], q[8] - q[2] };
                    const float cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
                    const float area = 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
                    attr[keys + t * 3 + 0] = records[triCluster[t]].mesh;
                    attr[keys + t * 3 + 1] = g_clusterCPU.triGeometry[t] & 0x3FFFFFFFu;
                    attr[keys + t * 3 + 2] = CBAsUint((std::max)(area, 1e-12f)); // (a sliver still counts a little: its vertices get a value)
                }
                const auto oct = [](const auto& n)
                {
                    const float l = std::fabs(n.x) + std::fabs(n.y) + std::fabs(n.z);
                    float x = l > 0.f ? n.x / l : 0.f, y = l > 0.f ? n.y / l : 0.f;
                    if (n.z < 0.f) { const float ox = x; x = (1.f - std::fabs(y)) * (ox >= 0.f ? 1.f : -1.f); y = (1.f - std::fabs(ox)) * (y >= 0.f ? 1.f : -1.f); }
                    const UINT qx = static_cast<UINT>((std::min)((std::max)(x * 0.5f + 0.5f, 0.f), 1.f) * 255.f + 0.5f);
                    const UINT qy = static_cast<UINT>((std::min)((std::max)(y * 0.5f + 0.5f, 0.f), 1.f) * 255.f + 0.5f);
                    return qx | (qy << 8);
                };
                for (UINT t = 0; t < numTris; t++)
                {
                    const UINT mesh = records[triCluster[t]].mesh, primitive = g_clusterCPU.triGeometry[t] & 0x3FFFFFFFu;
                    const std::vector<Graphics::Vertex>& vertices = scene.meshes[mesh].primitives[primitive].vertices;
                    UINT n[3];
                    for (int k = 0; k < 3; k++) n[k] = oct(vertices[triIndices[t * 3 + k]].normal);
                    attr[t * 8 + 6] = n[0] | (n[1] << 16); attr[t * 8 + 7] = n[2];
                }
                resources.swClusterAttrVerts = numVerts;
                SAFE_RELEASE(resources.swClusterAttr); SAFE_RELEASE(resources.swClusterAttrUpload);
                if (!CreateRawBuffer(d3d, resources, attr.data(), static_cast<UINT>(attr.size() * 4), slot + 4, &resources.swClusterAttr, &resources.swClusterAttrUpload,
                    D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) return false;
                CreateRawSRV(d3d, resources, resources.swClusterAttr, resources.swFixedSlot + 3);
                resources.swClusterAttrTris = numTris;
                resources.swClusterAttrBaked = false; resources.swClusterAttrRow = 0;
            }
            // The cells' arena: nodes (5 float4s each; a quarter of a node per triangle), triangles (3 float4s each, half as many again for those the
            // spatial splits put in two leaves)
            {
                const UINT arenaTris = (std::max)(d3d.clusterArenaTris, 1024u);
                const UINT nodeCapacity = arenaTris / 4, triCapacity = arenaTris / 2 * 9;
                for (int i = 0; i < 2; i++) SAFE_RELEASE(resources.swClusterArena[i]);
                ID3D12Resource* none = nullptr;
                if (!CreateRawBuffer(d3d, resources, nullptr, nodeCapacity * 80, resources.swProxyRootSlot + SW_CLUSTER_FLAT_SLOT + 0, &resources.swClusterArena[0], &none)) return false;
                if (!CreateRawBuffer(d3d, resources, nullptr, triCapacity * 16, resources.swProxyRootSlot + SW_CLUSTER_FLAT_SLOT + 1, &resources.swClusterArena[1], &none)) return false;
                CreateRawSRV(d3d, resources, resources.swClusterArena[0], resources.swFixedSlot + 1);
                CreateRawSRV(d3d, resources, resources.swClusterArena[1], resources.swFixedSlot + 2);
                g_clusterArena[0].Reset(nodeCapacity);
                g_clusterArena[1].Reset(triCapacity);
                // The moving instances' LOD BLASes: at the arena's start for good, copied in with the first snapshot
                UINT lodNodeOff = 0, lodTriOff = 0;
                if (!g_clusterLodPending[0].empty() && g_clusterArena[0].Alloc(static_cast<UINT>(g_clusterLodPending[0].size() / 5), lodNodeOff) &&
                    g_clusterArena[1].Alloc(static_cast<UINT>(g_clusterLodPending[1].size()), lodTriOff))
                {
                    for (size_t n = 0; n + 4 < g_clusterLodPending[0].size(); n += 5)
                    {
                        tinybvh::bvhvec4& n1 = g_clusterLodPending[0][n + 1];
                        n1.x = CBAsFloat(CBAsUint(n1.x) + lodNodeOff);
                        n1.y = CBAsFloat(CBAsUint(n1.y) + lodTriOff);
                    }
                    for (std::vector<UINT>& roots : resources.swClusterLodRoots) for (UINT& root : roots) root += lodNodeOff;
                    g_clusterLodOffsets[0] = lodNodeOff; g_clusterLodOffsets[1] = lodTriOff;
                }
                else if (!g_clusterLodPending[0].empty())
                {
                    log << "\n  Cluster BVH: the arena (app.clusterArenaTris) is too small for the moving instances' BLASes: they are not traced";
                    for (std::vector<UINT>& roots : resources.swClusterLodRoots) roots.clear();
                    g_clusterLodPending[0].clear(); g_clusterLodPending[1].clear();
                    g_clusterStatics = std::make_shared<ClusterStatics>(); // gathered again: none has a BLAS now (SWCanInstance)
                }
                resources.swClusterFlatNodesIndex = SWPackNodes(resources.swProxyRootIndex + SW_CLUSTER_FLAT_SLOT, 0, false, false);
                resources.swClusterFlatLive = false;
            }

            const double ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
            log << "\n  Cluster BVH: " << records.size() << " clusters in " << levels << " LOD levels, " << triIndices.size() / 3 << " triangles, "
                << pairs << " (instance, cluster) pairs; built in " << ms << " ms";
            return true;
        }

        // The grid's cells are centred on the multiples of cellSize. A cell holding more of the cut than the arena can
        // spare splits into the 8 of the next level (half the size), up to CLUSTER_CELL_LEVELS - 1 times: the level
        // is in the key's bits 60 to 62, each axis in 20 bits below
        static const int CLUSTER_CELL_LEVELS = 8;
        static uint64_t ClusterCellKey(const float p[3], float cellSize, int level)
        {
            uint64_t key = static_cast<uint64_t>(level) << 60;
            const float size = cellSize / static_cast<float>(1 << level);
            for (int a = 0; a < 3; a++) key |= ((static_cast<uint64_t>(static_cast<int64_t>(std::floor(p[a] / size + 0.5f)) + (1 << 19)) & 0xFFFFFu) << (40 - 20 * a));
            return key;
        }
        static std::unordered_set<uint64_t> g_clusterSplit; // the cells the last snapshot split (worker side: one snapshot at a time)

        // A cell of one large instance (CLUSTER_CELL_OWN | its slot): its BVH is in the instance's object space, where
        // its walls are as its artist laid them (mostly along the axes) however the instance is turned in the world
        static const uint64_t CLUSTER_CELL_OWN = 1ull << 63;

        // One cell's BVH: its clusters' triangles (world space; object space for an instance's own), with
        // (instance, primitive | flags, cluster tri) for the hit
        static void BuildClusterCell(const ClusterStatics& statics, const std::vector<uint64_t>& pairs, ClusterCellBuild& build)
        {
            const ClusterCPU& cpu = g_clusterCPU;
            const bool own = (build.key & CLUSTER_CELL_OWN) != 0;
            if (own && !pairs.empty())
            {
                // World to object: the inverse of the instance's transform
                const float (*m)[4] = statics[pairs[0] >> 32].m;
                const float c00 = m[1][1] * m[2][2] - m[1][2] * m[2][1], c01 = m[1][2] * m[2][0] - m[1][0] * m[2][2], c02 = m[1][0] * m[2][1] - m[1][1] * m[2][0];
                const float det = m[0][0] * c00 + m[0][1] * c01 + m[0][2] * c02, r = (std::fabs(det) > 1e-30f) ? 1.f / det : 0.f;
                float inv[3][3] = {
                    { c00 * r, (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * r, (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * r },
                    { c01 * r, (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * r, (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * r },
                    { c02 * r, (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * r, (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * r } };
                for (int a = 0; a < 3; a++)
                {
                    for (int b = 0; b < 3; b++) build.toCell[a * 4 + b] = inv[a][b];
                    build.toCell[a * 4 + 3] = -(inv[a][0] * m[0][3] + inv[a][1] * m[1][3] + inv[a][2] * m[2][3]);
                }
            }
            std::vector<tinybvh::bvhvec4> positions;
            std::vector<UINT> ids;
            for (int a = 0; a < 3; a++) { build.lo[a] = 1e30f; build.hi[a] = -1e30f; }
            for (uint64_t pair : pairs)
            {
                const ClusterStaticInstance& si = statics[pair >> 32];
                const UINT cluster = si.firstCluster + static_cast<UINT>(pair & 0xFFFFFFFFu);
                const UINT first = cpu.clusterFirstTri[cluster], count = cpu.clusterTris[cluster];
                for (UINT t = first; t < first + count; t++)
                {
                    const float* p = &cpu.triPositions[t * 9];
                    for (int k = 0; k < 3; k++)
                    {
                        const float* q = p + k * 3;
                        const float w[3] = { si.m[0][0] * q[0] + si.m[0][1] * q[1] + si.m[0][2] * q[2] + si.m[0][3],
                                             si.m[1][0] * q[0] + si.m[1][1] * q[1] + si.m[1][2] * q[2] + si.m[1][3],
                                             si.m[2][0] * q[0] + si.m[2][1] * q[1] + si.m[2][2] * q[2] + si.m[2][3] };
                        for (int a = 0; a < 3; a++) { build.lo[a] = (std::min)(build.lo[a], w[a]); build.hi[a] = (std::max)(build.hi[a], w[a]); }
                        if (own) positions.emplace_back(q[0], q[1], q[2], 0.f);
                        else positions.emplace_back(w[0], w[1], w[2], 0.f);
                    }
                    ids.insert(ids.end(), { si.instance, cpu.triGeometry[t] | (si.mirrored ? CLUSTER_GEOMETRY_MIRRORED : 0u), t });
                }
            }
            build.clusters = static_cast<UINT>(pairs.size());
            build.numTris = static_cast<UINT>(ids.size() / 3);
            if (build.numTris == 0) { build.removed = true; return; }
            if (build.numTris == 1) { for (int k = 0; k < 3; k++) positions.push_back(positions[k]); ids.insert(ids.end(), { ids[0], ids[1], ids[2] }); }
            tinybvh::BVH8_CWBVH tree;
            // On this thread only. With tinybvh's pool (a thread per core) each build filled every core, and the frame and
            // the driver waited: hitches of 2 to 4 times the frame while moving, at any thread priority. The cells build
            // side by side on the snapshot's workers instead, which leaves cores free; a full rebuild of a few large
            // cells takes longer (d-20k: about 240 ms in the background against 70), which the probes' own settling hides.
            tree.settings.enableThreading = false;
            // Spatial splits: the simplified triangles are large. RTXGI_CLUSTER_BUILD=quick (measurement): the binned build.
            static const bool quick = std::getenv("RTXGI_CLUSTER_BUILD") && std::string(std::getenv("RTXGI_CLUSTER_BUILD")) == "quick";
            if (quick) tree.Build(positions.data(), static_cast<UINT>(ids.size() / 3));
            else tree.BuildHQ(positions.data(), static_cast<UINT>(ids.size() / 3));
            for (uint32_t i = 0; i < tree.usedTriBlocks; i += 3)
            {
                const UINT id = CBAsUint(tree.bvh8Tris[i + 2].w);
                tree.bvh8Tris[i + 0].w = CBAsFloat(ids[id * 3 + 0]);
                tree.bvh8Tris[i + 1].w = CBAsFloat(ids[id * 3 + 1]);
                tree.bvh8Tris[i + 2].w = CBAsFloat(ids[id * 3 + 2]);
            }
            build.nodes.assign(tree.bvh8Data, tree.bvh8Data + tree.usedBlocks);
            build.tris.assign(tree.bvh8Tris, tree.bvh8Tris + tree.usedTriBlocks);
        }

        // A live cell, as the next snapshot's build sees it: what it was built from, and whether it may be rebuilt for
        // a change that can wait
        struct ClusterCellPrev { uint64_t cutHash, urgentHash, lazyHash; bool cooled; };

        // Runs on a worker thread (and starts more for the cells): reads only g_clusterCPU (unchanged once built) and
        // its arguments. previous: every live cell's hash.
        // The snapshot and its cell builds run below the frame's priority: they are background work, and at the same
        // priority up to six of them took cores from the render and driver threads (frames 2 to 4 ms longer while moving)
        struct ClusterBackgroundPriority
        {
            int before = THREAD_PRIORITY_NORMAL;
            ClusterBackgroundPriority() { before = GetThreadPriority(GetCurrentThread()); SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); }
            ~ClusterBackgroundPriority() { SetThreadPriority(GetCurrentThread(), before); }
        };

        static ClusterSnapshot BuildClusterSnapshot(std::array<float, 3> camera, float threshold, float cullSize, float cellSize, float ownSize, UINT cellMaxTris, UINT64 cutMaxTris, std::unordered_map<uint64_t, ClusterCellPrev> previous, bool cullResync, std::shared_ptr<const ClusterStatics> list)
        {
            const ClusterBackgroundPriority background;
            const auto start = std::chrono::high_resolution_clock::now();
            const ClusterCPU& cpu = g_clusterCPU;
            ClusterSnapshot snapshot;
            auto projected = [&](const ClusterStaticInstance& si, const float sphere[4], float error)
            {
                float c[3];
                for (int a = 0; a < 3; a++) c[a] = si.m[a][0] * sphere[0] + si.m[a][1] * sphere[1] + si.m[a][2] * sphere[2] + si.m[a][3] - camera[a];
                const float distance = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]) - sphere[3] * si.scale;
                return (error * si.scale) / (std::max)(distance, 0.01f);
            };
            // The cut, by cell: (instance slot, cluster) pairs in a fixed order, so a cell's hash only changes with its part of the cut
            std::unordered_map<uint64_t, std::vector<uint64_t>> lists;
            const ClusterStatics& statics = *list;
            // Per cell: its instances and their versions, hashed apart: those that can be traced as instances while the
            // cell is out of date (lazy: the rebuild can wait), and those that cannot (urgent)
            struct CellMembers { std::vector<std::pair<UINT, UINT>> list; uint64_t urgent = 0, lazy = 0; };
            std::unordered_map<uint64_t, CellMembers> members;
            // (one snapshot is in flight at a time, and only it reads or writes g_clusterWorkerCulled)
            if (cullResync) g_clusterWorkerCulled.clear();
            snapshot.cullFull = cullResync;
            if (g_clusterWorkerCulled.size() < statics.size()) g_clusterWorkerCulled.resize(statics.size(), 0u);
            // The instances in the cut: each its clusters' indices in cut [first, first + count) and their triangles
            struct Placed { UINT s, first, count, tris, levels; float size; }; // size: its radius over its distance
            std::vector<Placed> placed;
            std::vector<UINT> cut;
            for (UINT s = 0; s < static_cast<UINT>(statics.size()); s++)
            {
                const ClusterStaticInstance& si = statics[s];
                bool cull = false;
                float d2 = 0.f;
                if (si.active)
                {
                    for (int a = 0; a < 3; a++) { const float d = (std::max)((std::max)(si.lo[a] - camera[a], camera[a] - si.hi[a]), 0.f); d2 += d * d; }
                    // Too small to matter from here (its bounds' radius over its distance). Lights stay.
                    cull = !si.emissive && si.radius < cullSize * (std::max)(std::sqrt(d2), 0.01f);
                }
                // The frame thread is told of the changes: a culled instance is not looked at again until it changes.
                // (One in the cut is marked below, once the cut is known to fit.)
                if (!si.active || cull)
                {
                    const UINT mark = cull ? si.version + 1u : 0u;
                    if (g_clusterWorkerCulled[s] != mark) { g_clusterWorkerCulled[s] = mark; snapshot.cullChanges.push_back({ s, mark }); }
                }
                if (!si.active) continue;
                if (cull) { snapshot.culled++; continue; }
                // Its part of the cut
                Placed p = { s, static_cast<UINT>(cut.size()), 0, 0, 0u, si.emissive ? 1e30f : si.radius / (std::max)(std::sqrt(d2), 0.01f) };
                for (UINT k = 0; k < si.count; k++)
                {
                    const ClusterRecord& r = cpu.records[si.firstCluster + k];
                    const bool coarserTooCoarse = r.groupError >= 1e29f || projected(si, r.groupSphere, r.groupError) > threshold;
                    const bool finerNotNeeded = r.refinedError < 0.f || projected(si, r.refinedSphere, r.refinedError) <= threshold;
                    if (!(coarserTooCoarse && finerNotNeeded)) continue;
                    cut.push_back(k);
                    p.tris += cpu.clusterTris[si.firstCluster + k];
                    p.levels += r.level;
                }
                p.count = static_cast<UINT>(cut.size()) - p.first;
                placed.push_back(p);
            }
            // More of the cut than the arena can hold (cutMaxTris: room left for the cells being rebuilt to sit beside
            // their last builds): the instances that look smallest from here are culled until it fits, as those too
            // small to matter are. Dense clutter then thins from the far and small end, and what stays is all in cells,
            // not in the top level by the thousand as the instances of cells that never fit.
            {
                UINT64 total = 0;
                for (const Placed& p : placed) total += p.tris;
                if (total > cutMaxTris)
                {
                    std::sort(placed.begin(), placed.end(), [](const Placed& x, const Placed& y) { return x.size > y.size; });
                    // Each that still fits is kept, not only a prefix; the largest on screen and every emissive one (size
                    // 1e30) are kept even past the budget, so one oversized mesh cannot leave nothing traced.
                    UINT64 kept = 0; size_t keep = 0;
                    for (size_t i = 0; i < placed.size(); i++)
                    {
                        if (i == 0 || placed[i].size >= 1e30f || kept + placed[i].tris <= cutMaxTris)
                        {
                            kept += placed[i].tris;
                            std::swap(placed[keep++], placed[i]);
                        }
                    }
                    for (size_t i = keep; i < placed.size(); i++)
                    {
                        const UINT s = placed[i].s, mark = statics[s].version + 1u;
                        if (g_clusterWorkerCulled[s] != mark) { g_clusterWorkerCulled[s] = mark; snapshot.cullChanges.push_back({ s, mark }); }
                    }
                    snapshot.culled += static_cast<UINT>(placed.size() - keep);
                    snapshot.budgetCulled = static_cast<UINT>(placed.size() - keep);
                    placed.resize(keep);
                    // (back in slot order: the cells' hashes follow the order their instances are listed in)
                    std::sort(placed.begin(), placed.end(), [](const Placed& x, const Placed& y) { return x.s < y.s; });
                }
                for (const Placed& p : placed)
                {
                    if (g_clusterWorkerCulled[p.s] != 0u) { g_clusterWorkerCulled[p.s] = 0u; snapshot.cullChanges.push_back({ p.s, 0u }); }
                    snapshot.clusters += p.count;
                    snapshot.levelSum += p.levels;
                }
            }            // Its cell. A large instance has a BVH of its own, in its object space. A small one is whole in the grid
            // cell its centre is in (cells then overlap by no more than a small instance), merged with its neighbours:
            // a ray then walks one tree for the clutter of a region, not one per object. A cell with more of the cut
            // than cellMaxTris splits (and stays split until under a quarter of that, so that a level of detail
            // change at the limit does not rebuild it back and forth): dense clutter is many cells the arena can take
            // one at a time, nearest first, not one it can never take.
            std::vector<uint64_t> keyOf(placed.size(), 0);
            {
                std::vector<UINT> pending;
                for (UINT i = 0; i < static_cast<UINT>(placed.size()); i++)
                {
                    const ClusterStaticInstance& si = statics[placed[i].s];
                    if (2.f * si.radius >= ownSize) keyOf[i] = CLUSTER_CELL_OWN | placed[i].s;
                    else pending.push_back(i);
                }
                std::unordered_set<uint64_t> split;
                std::unordered_map<uint64_t, UINT> tris;
                for (int level = 0; level < CLUSTER_CELL_LEVELS && !pending.empty(); level++)
                {
                    tris.clear();
                    for (UINT i : pending)
                    {
                        const ClusterStaticInstance& si = statics[placed[i].s];
                        const float centre[3] = { 0.5f * (si.lo[0] + si.hi[0]), 0.5f * (si.lo[1] + si.hi[1]), 0.5f * (si.lo[2] + si.hi[2]) };
                        keyOf[i] = ClusterCellKey(centre, cellSize, level);
                        tris[keyOf[i]] += placed[i].tris;
                    }
                    std::vector<UINT> next;
                    for (UINT i : pending)
                    {
                        const UINT t = tris[keyOf[i]];
                        const bool over = t > cellMaxTris || (t > cellMaxTris / 4 && g_clusterSplit.count(keyOf[i]) != 0);
                        if (level + 1 < CLUSTER_CELL_LEVELS && over) { split.insert(keyOf[i]); next.push_back(i); }
                    }
                    pending.swap(next);
                }
                snapshot.splits = static_cast<UINT>(split.size());
                g_clusterSplit.swap(split);
            }
            std::unordered_map<uint64_t, float> nearest; // per cell: its nearest instance's distance from the camera, squared
            for (UINT i = 0; i < static_cast<UINT>(placed.size()); i++)
            {
                const Placed& p = placed[i];
                const ClusterStaticInstance& si = statics[p.s];
                std::vector<uint64_t>& wholeList = lists[keyOf[i]];
                CellMembers& cell = members[keyOf[i]];
                uint64_t& mix = si.hasBlas ? cell.lazy : cell.urgent;
                mix = (mix ^ ((static_cast<uint64_t>(p.s) << 32) | si.version)) * 1099511628211ull;
                cell.list.push_back({ p.s, si.version });
                for (UINT c = p.first; c < p.first + p.count; c++) wholeList.push_back((static_cast<uint64_t>(p.s) << 32) | cut[c]);
                float d2 = 0.f;
                for (int a = 0; a < 3; a++) { const float d = (std::max)((std::max)(si.lo[a] - camera[a], camera[a] - si.hi[a]), 0.f); d2 += d * d; }
                const auto found = nearest.find(keyOf[i]);
                if (found == nearest.end() || d2 < found->second) nearest[keyOf[i]] = d2;
            }
            snapshot.cellCount = static_cast<UINT>(lists.size());
            // The cells whose part changed, nearest first (when the arena is short, the far ones wait), and those that emptied
            std::vector<std::pair<float, const std::pair<const uint64_t, std::vector<uint64_t>>*>> order;
            for (const auto& entry : lists) order.push_back({ nearest[entry.first], &entry });
            std::sort(order.begin(), order.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
            std::vector<const std::vector<uint64_t>*> work;
            for (const auto& ordered : order)
            {
                const auto& entry = *ordered.second;
                if (entry.second.empty()) continue; // its instances' clusters are all culled or none is in the cut
                uint64_t hash = 1469598103934665603ull;
                for (uint64_t pair : entry.second) { hash ^= pair; hash *= 1099511628211ull; }
                CellMembers& cell = members[entry.first];
                const auto before = previous.find(entry.first);
                if (before != previous.end() && before->second.urgentHash == cell.urgent)
                {
                    if (before->second.cutHash == hash && before->second.lazyHash == cell.lazy) continue;
                    // What changed can wait: a level of detail (the live build is still a valid cut), or an instance
                    // that came to rest in the cell (traced as an instance meanwhile) or left it (the rays skip its
                    // triangles by its live word). The cell waits its turn, so the builds a busy cell costs are bounded.
                    if (!before->second.cooled) { snapshot.deferred++; continue; }
                }
                ClusterCellBuild build;
                build.key = entry.first; build.cutHash = hash; build.urgentHash = cell.urgent; build.lazyHash = cell.lazy;
                build.members = std::move(cell.list);
                snapshot.cells.push_back(std::move(build));
                work.push_back(&entry.second);
            }
            const size_t builds = work.size();
            for (const auto& entry : previous)
            {
                const auto now = lists.find(entry.first);
                if (now != lists.end() && !now->second.empty()) continue;
                ClusterCellBuild build;
                build.key = entry.first; build.removed = true;
                snapshot.cells.push_back(std::move(build));
            }
            snapshot.selectMs = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();

            std::atomic<size_t> next(0);
            const auto run = [&]() { const ClusterBackgroundPriority background; for (size_t i = next++; i < builds; i = next++) BuildClusterCell(statics, *work[i], snapshot.cells[i]); };
            const size_t threads = (std::min)(builds, static_cast<size_t>((std::max)(2u, (std::min)(8u, std::thread::hardware_concurrency())) - 2));
            std::vector<std::thread> pool;
            for (size_t t = 1; t < threads; t++) pool.emplace_back(run);
            run();
            for (std::thread& thread : pool) thread.join();
            snapshot.ms = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - start).count();
            return snapshot;
        }

        // The cluster triangles' attributes, baked from their materials' textures: once
        void BakeClusterAttributes(Globals& d3d, Resources& resources, ID3D12PipelineState* pso)
        {
            if (!pso || !resources.swClusterAttr || resources.swClusterAttrBaked) return;
            D3D12_RESOURCE_BARRIER barrier = {};
            barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            barrier.Transition.pResource = resources.swClusterAttr;
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_GENERIC_READ;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);
            d3d.cmdList[d3d.frameIndex]->SetComputeRootUnorderedAccessView(resources.swVoxelCacheParamIndex, resources.swClusterAttr->GetGPUVirtualAddress());
            // An eighth of the vertices a frame, in rows (all at once was 130 ms of GPU at Sponza's load; a row a frame
            // kept the cells from the probe rays for 500 frames with 20,000 boxes), a group of 64 threads a vertex
            // (ClusterBakeRGS.hlsl). The constants' depth carries the first row + 1, the dispatch's is 1; the first cut
            // waits for the last row. (A row is 32,768 vertices: one group each, within the 65,535 a dispatch allows.)
            const UINT row = 32768;
            const UINT totalRows = (std::max)(DivRoundUp(resources.swClusterAttrVerts, row), 1u);
            const UINT rows = (std::min)(DivRoundUp(totalRows, 8u), totalRows - (std::min)(resources.swClusterAttrRow, totalRows));
            const UINT consts[4] = { row * 64u, rows, resources.swClusterAttrRow + 1u, resources.swNodesIndex };
            d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(resources.swRootParamIndex, 4, consts, 0);
            d3d.cmdList[d3d.frameIndex]->SetPipelineState(pso);
            if (rows > 0) d3d.cmdList[d3d.frameIndex]->Dispatch(row, rows, 1);
            barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);
            resources.swClusterAttrRow += rows;
            if (resources.swClusterAttrRow >= totalRows) resources.swClusterAttrBaked = true;
        }

        static void ClusterArenaBarrier(Globals& d3d, Resources& resources, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER barriers[2] = {};
            for (int i = 0; i < 2; i++)
            {
                barriers[i].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barriers[i].Transition.pResource = resources.swClusterArena[i];
                barriers[i].Transition.StateBefore = before;
                barriers[i].Transition.StateAfter = after;
                barriers[i].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            }
            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(2, barriers);
        }

        // A finished snapshot: its cells' BVHs into the arena, and the cells the top level lists from the next frame
        static bool ApplyClusterSnapshot(Globals& d3d, Resources& resources, ClusterSnapshot& snapshot, std::ofstream& log)
        {
            const auto applyStart = std::chrono::high_resolution_clock::now();
            // What the snapshot before this one replaced: no frame's top level lists it any more
            for (const std::array<UINT, 4>& range : g_clusterFreeLater) { g_clusterArena[0].Free(range[0], range[1]); g_clusterArena[1].Free(range[2], range[3]); }
            g_clusterFreeLater.clear();

            UINT64 bytes = 0;
            for (const ClusterCellBuild& build : snapshot.cells) bytes += (build.nodes.size() + build.tris.size()) * 16;
            bytes += (g_clusterLodPending[0].size() + g_clusterLodPending[1].size()) * 16;
            ID3D12Resource* upload = nullptr;
            UINT8* ptr = nullptr;
            ClusterUpload* slot = nullptr;
            if (bytes > 0)
            {
                // The smallest free one that is large enough; else a new one (a power of two, at least 4 MiB), the
                // free ones beyond four let go of first
                for (ClusterUpload& u : g_clusterUploads)
                    if (u.frame + MAX_FRAMES_IN_FLIGHT + 1 <= d3d.frameCounter && u.size >= bytes && (!slot || u.size < slot->size)) slot = &u;
                if (!slot)
                {
                    size_t free = 0;
                    for (size_t k = g_clusterUploads.size(); k-- > 0;)
                        if (g_clusterUploads[k].frame + MAX_FRAMES_IN_FLIGHT + 1 <= d3d.frameCounter && ++free > 4) { SAFE_RELEASE(g_clusterUploads[k].buffer); g_clusterUploads.erase(g_clusterUploads.begin() + k); }
                    UINT64 size = 4ull << 20;
                    while (size < bytes) size *= 2;
                    ClusterUpload u; u.size = size;
                    BufferDesc desc = { size, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                    // (no upload buffer: the snapshot is dropped, and taken again)
                    if (!CreateBuffer(d3d, desc, &u.buffer)) { g_clusterStaticsDirty = true; g_clusterCullResync = true; return false; }
                    D3D12_RANGE none = {};
                    if (FAILED(u.buffer->Map(0, &none, reinterpret_cast<void**>(&u.ptr)))) { u.buffer->Release(); g_clusterStaticsDirty = true; g_clusterCullResync = true; return false; }
                    g_clusterUploads.push_back(u);
                    slot = &g_clusterUploads.back();
                }
                slot->frame = d3d.frameCounter;
                upload = slot->buffer; ptr = slot->ptr;
                ClusterArenaBarrier(d3d, resources, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            UINT64 offset = 0;
            UINT built = 0, failed = 0;
            const size_t liveWords = resources.swClusterInstLive.size();
            if (snapshot.cullFull) g_clusterCulledMark.clear();
            if (g_clusterCulledMark.size() < liveWords / 2) g_clusterCulledMark.resize(liveWords / 2, 0u);
            // A cell build lets go of an instance: its word is free, or says that the snapshots culled it for its size
            const auto release = [&](UINT i, UINT buildId)
            {
                const size_t w = 2 * static_cast<size_t>(i);
                if (w + 1 >= liveWords || resources.swClusterInstLive[w] != buildId) return;
                const UINT mark = g_clusterCulledMark[i];
                resources.swClusterInstLive[w] = mark ? SW_LIVE_CULLED : 0u;
                if (mark) resources.swClusterInstLive[w + 1] = mark - 1u;
            };
            for (int i = 0; i < 2; i++)
            {
                std::vector<tinybvh::bvhvec4>& pending = g_clusterLodPending[i];
                if (pending.empty()) continue;
                memcpy(ptr + offset, pending.data(), pending.size() * 16);
                d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(resources.swClusterArena[i], static_cast<UINT64>(g_clusterLodOffsets[i]) * (i == 0 ? 80 : 16), upload, offset, pending.size() * 16);
                offset += pending.size() * 16;
                pending.clear(); pending.shrink_to_fit();
            }
            for (ClusterCellBuild& build : snapshot.cells)
            {
                const auto live = g_clusterCells.find(build.key);
                if (build.removed)
                {
                    if (live != g_clusterCells.end())
                    {
                        for (UINT i : live->second.members) release(i, live->second.id);
                        g_clusterFreeLater.push_back({ live->second.nodeOff, live->second.nodeCount, live->second.triOff, live->second.triCount });
                        g_clusterCells.erase(live);
                    }
                    continue;
                }
                const UINT nodeCount = static_cast<UINT>(build.nodes.size() / 5), triCount = static_cast<UINT>(build.tris.size());
                UINT nodeOff = 0, triOff = 0;
                if (live == g_clusterCells.end() && g_clusterCells.size() >= SW_CELL_MAX) { failed++; continue; } // no room in the top level
                if (!g_clusterArena[0].Alloc(nodeCount, nodeOff)) { failed++; continue; }
                if (!g_clusterArena[1].Alloc(triCount, triOff)) { g_clusterArena[0].Free(nodeOff, nodeCount); failed++; continue; } // the cell keeps its last BVH
                for (size_t n = 0; n + 4 < build.nodes.size(); n += 5)
                {
                    tinybvh::bvhvec4& n1 = build.nodes[n + 1];
                    n1.x = CBAsFloat(CBAsUint(n1.x) + nodeOff); // child node base, in nodes
                    n1.y = CBAsFloat(CBAsUint(n1.y) + triOff);  // triangle base, in float4s
                }
                memcpy(ptr + offset, build.nodes.data(), build.nodes.size() * 16);
                d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(resources.swClusterArena[0], static_cast<UINT64>(nodeOff) * 80, upload, offset, build.nodes.size() * 16);
                offset += build.nodes.size() * 16;
                memcpy(ptr + offset, build.tris.data(), build.tris.size() * 16);
                d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(resources.swClusterArena[1], static_cast<UINT64>(triOff) * 16, upload, offset, build.tris.size() * 16);
                offset += build.tris.size() * 16;
                if (live != g_clusterCells.end()) g_clusterFreeLater.push_back({ live->second.nodeOff, live->second.nodeCount, live->second.triOff, live->second.triCount });
                if (live != g_clusterCells.end())
                    for (UINT i : live->second.members) release(i, live->second.id);
                ClusterCellLive& cell = g_clusterCells[build.key];
                cell.id = ++g_clusterBuildId;
                while (cell.id == 0 || cell.id == SW_LIVE_CULLED) cell.id = ++g_clusterBuildId; // 0 is no build
                cell.builtFrame = d3d.frameCounter;
                cell.cutHash = build.cutHash; cell.urgentHash = build.urgentHash; cell.lazyHash = build.lazyHash;
                cell.members.clear();
                for (const std::pair<UINT, UINT>& member : build.members)
                {
                    cell.members.push_back(member.first);
                    if (2 * member.first + 1 >= liveWords) continue;
                    resources.swClusterInstLive[2 * member.first] = cell.id;
                    resources.swClusterInstLive[2 * member.first + 1] = member.second;
                }
                cell.nodeOff = nodeOff; cell.nodeCount = nodeCount; cell.triOff = triOff; cell.triCount = triCount;
                memcpy(cell.lo, build.lo, sizeof(cell.lo)); memcpy(cell.hi, build.hi, sizeof(cell.hi));
                memcpy(cell.toCell, build.toCell, sizeof(cell.toCell));
                cell.numTris = build.numTris; cell.clusters = build.clusters;
                built++;
            }
            if (upload)
            {
                ClusterArenaBarrier(d3d, resources, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_GENERIC_READ);
            }

            resources.swClusterCells.clear();
            UINT tris = 0, clusters = 0, dropped = 0;
            for (const auto& entry : g_clusterCells)
            {
                tris += entry.second.numTris; clusters += entry.second.clusters;
                if (resources.swClusterCells.size() >= SW_CELL_MAX) { dropped++; continue; }
                SWClusterCell cell;
                memcpy(cell.lo, entry.second.lo, sizeof(cell.lo)); memcpy(cell.hi, entry.second.hi, sizeof(cell.hi));
                memcpy(cell.toCell, entry.second.toCell, sizeof(cell.toCell));
                cell.root = entry.second.nodeOff;
                cell.triOff = entry.second.triOff; cell.triCount = entry.second.triCount;
                cell.id = entry.second.id;
                cell.key = entry.first;
                cell.stale = true; // until UpdateClusterCells has looked
                resources.swClusterCells.push_back(cell);
            }
            resources.swClusterFlatTris = tris;
            resources.swClusterLeaves = clusters;
            resources.swClusterCellsBuilt = built;
            resources.swClusterFlatMs = snapshot.ms;
            resources.swClusterSelectMs = snapshot.selectMs;
            resources.swClusterDropped = dropped;
            if (snapshot.deferred || failed) g_clusterStaticsDirty = true; // their turn comes; a build that found no room is tried again
            resources.swClusterWinFailed += failed;
            // The instances this snapshot culled for their size, or no longer does (after the cells: one that a rebuilt
            // cell let go of has a free word now; one that a cell still holds stays that cell's)
            if (snapshot.cullFull) for (size_t w = 0; w + 1 < liveWords; w += 2) if (resources.swClusterInstLive[w] == SW_LIVE_CULLED) resources.swClusterInstLive[w] = 0u;
            for (const std::pair<UINT, UINT>& change : snapshot.cullChanges)
            {
                const size_t w = 2 * static_cast<size_t>(change.first);
                if (w + 1 >= liveWords) continue;
                g_clusterCulledMark[change.first] = change.second;
                UINT& id = resources.swClusterInstLive[w];
                // One no longer culled that no cell build holds yet stays culled until the build of its cell that takes
                // it in is applied (that cell's hash has changed, so it is rebuilt in its turn). It was too small to
                // matter a moment ago, so leaving it out a little longer costs nothing to see; tracing it as an instance
                // meanwhile put thousands in the top level while the camera moved (its build every frame, 2 to 4 ms).
                if (change.second) { if (id == 0u || id == SW_LIVE_CULLED) { id = SW_LIVE_CULLED; resources.swClusterInstLive[w + 1] = change.second - 1u; } }
            }
            g_clusterApplyCount++;
            resources.swClusterLiveEpoch++;
            resources.swClusterWinDeferred = (std::max)(resources.swClusterWinDeferred, snapshot.deferred);
            resources.swClusterWinSnapshots++;
            resources.swClusterWinCells += built;
            resources.swClusterWinBytes += bytes;
            resources.swClusterWinMaxMs = (std::max)(resources.swClusterWinMaxMs, snapshot.ms);
            resources.swClusterWinApplyMaxMs = (std::max)(resources.swClusterWinApplyMaxMs, std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - applyStart).count());
            resources.swClusterFlatLive = true;
            static UINT logged = 0;
            if (logged++ < 24 || failed) log << "\nCluster LOD snapshot: " << g_clusterCells.size() << " cells (" << built << " rebuilt" << (failed ? ", " + std::to_string(failed) + " NOT, arena full" : "") << (snapshot.splits ? ", " + std::to_string(snapshot.splits) + " split" : "") << (snapshot.budgetCulled ? ", " + std::to_string(snapshot.budgetCulled) + " culled to fit the arena" : "")
                << "), " << clusters << " clusters, " << tris << " triangles, cut's mean level " << (snapshot.clusters ? static_cast<double>(snapshot.levelSum) / snapshot.clusters : 0.0) << ", " << snapshot.culled << " instances culled; cut selected in " << snapshot.selectMs << " ms, all in " << snapshot.ms
                << " ms; arena " << g_clusterArena[0].used * 80 / 1048576 << "+" << g_clusterArena[1].used * 16 / 1048576 << " MiB used" << std::flush;
            return true;
        }

        // Every frame. True once a snapshot is up (from the first call: that one is waited for).
        bool UpdateClusterSingleBVH(Globals& d3d, Resources& resources, const float cameraPosition[3], float errorThreshold, std::ofstream& log)
        {
            if (!g_clusterCPU.ready || !resources.swClusterArena[0]) return false;
            const auto launch = [&]()
            {
                for (int a = 0; a < 3; a++) resources.swClusterEye[a] = g_clusterFlatCamera[a] = cameraPosition[a];
                g_clusterFlatThreshold = errorThreshold;
                g_clusterFlatCull = d3d.instanceCullSize;
                const std::array<float, 3> camera = { cameraPosition[0], cameraPosition[1], cameraPosition[2] };
                std::unordered_map<uint64_t, ClusterCellPrev> previous;
                for (const auto& entry : g_clusterCells)
                    previous[entry.first] = { entry.second.cutHash, entry.second.urgentHash, entry.second.lazyHash, d3d.frameCounter - entry.second.builtFrame >= d3d.clusterRebuildCooldown };
                g_clusterLaunchFrame = d3d.frameCounter;
                g_clusterFlatBuild = std::async(std::launch::async, BuildClusterSnapshot, camera, errorThreshold, d3d.instanceCullSize, g_clusterCellSize, d3d.clusterOwnSize, (std::max)(d3d.clusterArenaTris / 4u, 4096u), static_cast<UINT64>(d3d.clusterArenaTris) * 3 / 5, std::move(previous), g_clusterCullResync,
                    std::shared_ptr<const ClusterStatics>(g_clusterStatics));
                g_clusterStaticsDirty = false;
                g_clusterCullResync = false;
            };
            // None is waited for. Until the first is up the probe rays trace the proxy or the full BVH (DDGI_D3D12.cpp);
            // waiting for it was a frame of 116 ms at Sponza's load. One after a camera jump: the probes stay where they
            // were, with the old place's cut, until it is up (swClusterJumpPending)
            if (!resources.swClusterFlatLive && !g_clusterFlatBuild.valid()) launch();
            if (g_clusterFlatBuild.valid())
            {
                // (the first not while the cells' attributes are being baked: BakeClusterAttributes, from the probe
                // trace; if that has not started, as with DDGI off, the cut comes up as before)
                if ((resources.swClusterFlatLive || resources.swClusterAttrBaked || resources.swClusterAttrRow == 0) && g_clusterFlatBuild.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
                {
                    ClusterSnapshot snapshot = g_clusterFlatBuild.get();
                    const bool first = !resources.swClusterFlatLive;
                    if (!ApplyClusterSnapshot(d3d, resources, snapshot, log)) return false;
                    // (the first: the probes traced the proxy until now, so they start again on the cut)
                    if (first && resources.swClusterFlatLive) resources.swClusterJumped = true;
                    // The first started since a camera jump: the new place's cut is up, so the cascades snap to it and the
                    // probes start again (DDGI_D3D12.cpp). Until now they stayed at the old place, traced with its cut;
                    // waiting for this one on the jump's frame instead was a frame of 45 ms with 100 Sponzas.
                    if (g_clusterJumpFrame != ~0u && g_clusterLaunchFrame >= g_clusterJumpFrame)
                    {
                        g_clusterJumpFrame = ~0u;
                        resources.swClusterJumpPending = false;
                        resources.swClusterJumped = true;
                    }
                }
            }
            else
            {
                // The next as soon as the camera has moved a little or a setting changed: the camera is taken to be
                // moving all the time. Only the cells whose part of the cut changed are rebuilt.
                float moved = 0.f;
                for (int a = 0; a < 3; a++) moved += (cameraPosition[a] - g_clusterFlatCamera[a]) * (cameraPosition[a] - g_clusterFlatCamera[a]);
                // (a change to the instances at rest alone: not more often than every 4th frame)
                // (and after a camera jump or world change: its hold on the cascades ends only with a snapshot started since,
                // which a world change, the camera where it was, would not otherwise start)
                if (g_clusterJumpFrame != ~0u || moved > 0.25f * 0.25f || (g_clusterStaticsDirty && d3d.frameCounter - g_clusterLaunchFrame >= 4) || errorThreshold != g_clusterFlatThreshold || d3d.instanceCullSize != g_clusterFlatCull) launch();
            }
            return resources.swClusterFlatLive;
        }

        void UpdateClusterCells(Globals& d3d, Resources& resources, const Scenes::Scene& scene)
        {
            const auto t0 = std::chrono::high_resolution_clock::now();
            const auto since = [](std::chrono::high_resolution_clock::time_point t) { return std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t).count(); };
            resources.swPhaseMs[0] = resources.swPhaseMs[1] = resources.swPhaseMs[2] = 0.0;
            UpdateClusterStatics(resources, scene);
            resources.swPhaseMs[0] = since(t0);
            if (!(d3d.softwareRT && d3d.softwareClusters) || !g_clusterCPU.ready || !g_clusterLog)
            {
                // (no cut to wait for: a teleport's pending hold on the cascades ends)
                g_clusterJumpFrame = ~0u; resources.swClusterJumpPending = false;
                return;
            }
            const auto& eyePos = scene.GetActiveCamera().data.position;
            const float eye[3] = { eyePos.x, eyePos.y, eyePos.z };
            static float lastEye[3] = { 0.f, 0.f, 0.f };
            float jump = 0.f;
            for (int a = 0; a < 3; a++) { jump += (eye[a] - lastEye[a]) * (eye[a] - lastEye[a]); lastEye[a] = eye[a]; }
            // A teleport (the camera moved further than a frame's travel), or the game said the world changed (a load
            // door between two places that share coordinates): the probes start again once a snapshot for the new place
            // is up (UpdateClusterSingleBVH), and stay as they are until then
            if (resources.swClusterFlatLive && (jump > d3d.clusterJumpDistance * d3d.clusterJumpDistance || resources.swWorldChanged)) { g_clusterJumpFrame = d3d.frameCounter; resources.swClusterJumpPending = true; }
            resources.swWorldChanged = false;
            const auto t1 = std::chrono::high_resolution_clock::now();
            UpdateClusterSingleBVH(d3d, resources, eye, d3d.clusterError, *g_clusterLog);
            resources.swPhaseMs[1] = since(t1);
            const auto t2 = std::chrono::high_resolution_clock::now();
            struct Timed { double& out; std::chrono::high_resolution_clock::time_point t; ~Timed() { out = std::chrono::duration<double, std::milli>(std::chrono::high_resolution_clock::now() - t).count(); } } timed{ resources.swPhaseMs[2], t2 };

            // The cells that hold an instance which is no longer as they hold it: their triangles are checked against
            // the live words. By each cell's own members, so that one whose instance now belongs to another cell's
            // build is flagged as well.
            static uint32_t staleEpoch = 0xFFFFFFFFu; static UINT staleApply = 0xFFFFFFFFu;
            if (staleEpoch == scene.staticEpoch && staleApply == g_clusterApplyCount) return;
            staleEpoch = scene.staticEpoch; staleApply = g_clusterApplyCount;
            for (SWClusterCell& cell : resources.swClusterCells)
            {
                cell.stale = false;
                const auto live = g_clusterCells.find(cell.key);
                if (live == g_clusterCells.end()) { cell.stale = true; continue; }
                for (UINT i : live->second.members)
                    if (i >= scene.instances.size() || SWLiveCell(resources, scene, i) != cell.id) { cell.stale = true; break; }
            }
        }

        void CleanupClusterBVH(Resources& resources)
        {
            g_clusterLog = nullptr;
            g_clusterJumpFrame = ~0u; resources.swClusterJumpPending = false;
            if (g_clusterFlatBuild.valid()) g_clusterFlatBuild.wait();
            g_clusterFlatBuild = std::future<ClusterSnapshot>();
            for (int i = 0; i < 2; i++) SAFE_RELEASE(resources.swClusterArena[i]);
            for (ClusterUpload& upload : g_clusterUploads) SAFE_RELEASE(upload.buffer);
            g_clusterUploads.clear();
            SAFE_RELEASE(resources.swClusterTriCluster);
            SAFE_RELEASE(resources.swClusterTriClusterUpload);
            SAFE_RELEASE(resources.swClusterAttr);
            SAFE_RELEASE(resources.swClusterAttrUpload);
            resources.swClusterFlatLive = false;
            resources.swClusterCells.clear();
            g_clusterCells.clear();
            g_clusterFreeLater.clear();
            g_clusterFlatCamera[0] = g_clusterFlatCamera[1] = g_clusterFlatCamera[2] = 1e30f;
            for (int i = 0; i < 4; i++) { SAFE_RELEASE(resources.swClusterBuffers[i]); SAFE_RELEASE(resources.swClusterUploads[i]); }
        }
    }
}
