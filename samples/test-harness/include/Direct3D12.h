/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#pragma once

#include <dxgi1_6.h>
#include <d3d12.h>
#include "rtxgi/D3D12Compat.h"

#ifdef GFX_PERF_MARKERS
#include <pix.h>
#endif

#include <rtxgi/ddgi/DDGIVolume.h>

namespace Graphics
{
    namespace D3D12
    {
        static const D3D12_HEAP_PROPERTIES defaultHeapProps = { D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
        static const D3D12_HEAP_PROPERTIES uploadHeapProps = { D3D12_HEAP_TYPE_UPLOAD, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };
        static const D3D12_HEAP_PROPERTIES readbackHeapProps = { D3D12_HEAP_TYPE_READBACK, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 0, 0 };

        bool Check(HRESULT hr, std::string fileName, uint32_t lineNumber);
        #define D3DCHECK(hr) if(!Check(hr, __FILE__, __LINE__)) { return false; }

    #ifdef GFX_PERF_INSTRUMENTATION
        #define GPU_TIMESTAMP_BEGIN(x) d3d.cmdList[d3d.frameIndex]->EndQuery(d3dResources.timestampHeap, D3D12_QUERY_TYPE_TIMESTAMP, x);
        #define GPU_TIMESTAMP_END(x) d3d.cmdList[d3d.frameIndex]->EndQuery(d3dResources.timestampHeap, D3D12_QUERY_TYPE_TIMESTAMP, x);
    #else
        #define GPU_TIMESTAMP_BEGIN(x) 
        #define GPU_TIMESTAMP_END(x) 
    #endif

        enum class EHeapType
        {
            DEFAULT = 0,
            UPLOAD = 1,
            READBACK = 2
        };

        // The static scene's world space bounds
        struct SoftwareRTGeometry
        {
            float boundsMin[3] = {};
            float boundsMax[3] = {};
        };

        static const UINT SW_PROXY_MAX_LEVELS = 6;  // MAX_DDGIVOLUMES: a level per cascade
        static const UINT SW_PROXY_LEVEL_SLOTS = 3; // vertices, indices, one unused (the slots keep their numbers)
        static const UINT SW_PROXY_INSTANCE_SLOT = 4 + SW_PROXY_MAX_LEVELS * SW_PROXY_LEVEL_SLOTS + 5; // after the levels and 5 unused slots; moving instances: BLAS nodes, BLAS triangles, top level
        static const UINT SW_CLUSTER_SLOT = SW_PROXY_INSTANCE_SLOT + 3; // cluster LOD: nodes, triangles, indices, records, then 2 unused
        static_assert(SW_CLUSTER_SLOT == 30, "SW_CLUSTER_SLOT in SoftwareRayGen.hlsl");
        static const UINT SW_CLUSTER_FLAT_SLOT = SW_CLUSTER_SLOT + 6; // cluster LOD, one BVH: 2 sets (nodes, triangles), then each cluster tri's cluster
        static_assert(SW_CLUSTER_FLAT_SLOT == 36, "SW_CLUSTER_FLAT_SLOT in SoftwareRayGen.hlsl");
        // The Direct3D 11 style bindings of the software ray tracing kernel (SWKernel.hlsl), at the descriptor heap's
        // end: fixed registers (t0.., space5) in place of the bindless arrays. Top level, arena nodes, arena
        // triangles, baked attributes, blue noise.
        static const UINT SW_FIXED_SLOTS = 8;
        static const UINT SW_PROXY_SLOTS = SW_CLUSTER_FLAT_SLOT + 5; // 2 BVH sets, the levels, 5 unused, instances, clusters, the cut's BVH
        static_assert(SW_PROXY_INSTANCE_SLOT == 27, "SW_INSTANCE_SLOT in SoftwareRayGen.hlsl");
        static const UINT SW_INSTANCE_MAX = 65536;         // instances the top level holds
        static const UINT SW_INSTANCE_TOP_NODES = 2 * SW_INSTANCE_MAX;
        // The top level, in float4s: a header (static root, movers' root, first record, instance count), 2 per node, then 4 per instance
        static const UINT SW_CELL_MAX = 32768;              // cluster LOD cells the top level holds
        static const UINT SW_LIVE_MAX = 4 * SW_INSTANCE_MAX; // scene instances with a live word
        static const UINT SW_INSTANCE_TOP_BYTES = 16 * (1 + 2 * (SW_INSTANCE_TOP_NODES + 2 * SW_CELL_MAX) + 4 * (SW_INSTANCE_MAX + SW_CELL_MAX) + SW_LIVE_MAX / 4);
        struct SWClusterCell { float lo[3], hi[3]; float toCell[12]; UINT root; UINT id; uint64_t key; bool stale; UINT triOff = 0, triCount = 0; }; // a cluster LOD cell: its world bounds, its BVH's root node in the arena, its triangles there (float4s: 3 a triangle; the voxel clipmap's RTXGI_SW_VOXEL_CELLS build reads them)

        struct SWDynamicDraw { UINT instance; UINT geometry; UINT indexCount; }; // a moving primitive, rasterized

        // The ray tracing proxy's CPU side, kept until its CWBVH8 is built (SoftwareRT_D3D12.cpp)
        struct SoftwareProxyCPU
        {
            std::vector<float>   positions;  // world space, 3 per vertex
            std::vector<UINT>    indices;    // 3 per triangle
            std::vector<UINT>    geometry;   // per triangle: material index and SW_GEOMETRY_* flags
            std::vector<uint8_t> alpha;      // per triangle: alpha tested (gets the opaque approximation)
        };

        // A level of the ray tracing proxy (SoftwareRT_D3D12.cpp)
        struct SoftwareProxyLevel
        {
            ID3D12Resource*  buffers[SW_PROXY_LEVEL_SLOTS] = {}; // vertices, indices, unused
            ID3D12Resource*  uploads[SW_PROXY_LEVEL_SLOTS] = {};
            ID3D12Resource*  readback = nullptr;    // the baked vertices, for the alpha coverage
            SoftwareProxyCPU cpu;
            UINT             numVerts = 0;
            UINT             bakeTris = 0;          // its triangles (before the coverage drops some)
            float            error = 0.f;           // simplification error, world units
            float            voxelSize = 0.f;       // the unit its clipmap shell's box is measured in, world units
        };

        struct BufferDesc
        {
            UINT64 size = 0;
            UINT64 alignment = 0;
            EHeapType heap = EHeapType::UPLOAD;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
        };

        struct TextureDesc
        {
            UINT width = 0;
            UINT height = 0;
            UINT arraySize = 1;
            UINT mips = 1;
            DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
            D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_GENERIC_READ;
            D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE;
        };

        struct RasterDesc
        {
            UINT numInputLayouts = 0;
            D3D12_INPUT_ELEMENT_DESC* inputLayoutDescs = nullptr;
            D3D12_BLEND_DESC blendDesc = {};
            D3D12_RASTERIZER_DESC rasterDesc = {};
        };

        struct AccelerationStructure
        {
            ID3D12Resource* as = nullptr;
            ID3D12Resource* scratch = nullptr;
            ID3D12Resource* instances = nullptr;        // only used in TLAS
            ID3D12Resource* instancesUpload = nullptr;  // only used in TLAS

            void Release()
            {
                SAFE_RELEASE(as);
                SAFE_RELEASE(scratch);
                SAFE_RELEASE(instances);
                SAFE_RELEASE(instancesUpload);
            }
        };

        struct Features
        {
            UINT waveLaneCount;
        };

        struct Globals
        {
            IDXGIFactory7*               factory = nullptr;
            ID3D12Device6*               device = nullptr;
            ID3D12CommandQueue*          cmdQueue = nullptr;
            ID3D12CommandAllocator*      cmdAlloc[MAX_FRAMES_IN_FLIGHT] = { nullptr, nullptr };
            ID3D12GraphicsCommandList4*  cmdList[MAX_FRAMES_IN_FLIGHT] = { nullptr, nullptr };

            IDXGISwapChain4*             swapChain = nullptr;
            ID3D12Resource*              backBuffer[MAX_FRAMES_IN_FLIGHT] = { nullptr, nullptr };

            ID3D12Fence*                 fence[MAX_FRAMES_IN_FLIGHT] = { nullptr, nullptr };
            ID3D12Fence*                 immediateFence = nullptr;
            HANDLE                       fenceEvent[MAX_FRAMES_IN_FLIGHT];
            HANDLE                       immediateFenceEvent;
            UINT                         frameIndex = 0;
            UINT                         frameNumber = 0;      // reset to 1 when the camera moves (path tracer accumulation)
            UINT                         frameCounter = 0;     // frames since start, never reset: for anything that counts frames apart

            D3D12_VIEWPORT               viewport;
            D3D12_RECT                   scissor;

            GLFWwindow*                  window = nullptr;
            RECT                         windowRect = {};

            Shaders::ShaderCompiler      shaderCompiler;

            Features                     features = {};

            // For Windowed->Fullscreen->Windowed transitions
            int                          x = 0;
            int                          y = 0;
            int                          windowWidth = 0;
            int                          windowHeight = 0;

            int                          width = 0;
            int                          height = 0;
            bool                         vsync = true;
            bool                         vsyncChanged = false;
            int                          fullscreen = 0;
            bool                         fullscreenChanged = false;

            bool                         allowTearing = false;
            bool                         supportsShaderExecutionReordering = false;

            bool                         softwareRT = false;   // trace rays with the TinyBVH compute path instead of DXR
            bool                         softwareProxy = true;      // software probe rays trace the simplified proxy (SoftwareRT_D3D12.cpp)
            bool                         softwareClusters = true;   // software probe rays trace the cluster LOD cut (ClusterBVH_D3D12.cpp)
            bool                         softwareVoxels = false;    // prototype: the static scene as a voxel clipmap for probe rays (SoftwareRT_D3D12.cpp, UpdateSoftwareVoxels)
            float                        clusterError = 4.0f;        // its error threshold, over the camera distance
            uint32_t                     clusterTriangles = 128;     // triangles a cluster (at load)
            bool                         clusterMergePrimitives = true; // a DAG a mesh across its primitives (at load)
            bool                         dx11Compatible = true;      // cluster LOD's probe rays read their scene through fixed registers only (no bindless arrays, textures or vertex buffers): what Direct3D 11 can bind; used at load
            bool                         clusterBaked = true;        // cluster LOD hits are shaded from attributes baked per cluster triangle (no textures or vertices at trace time); used at load
            UINT                         clusterAlpha = 1;           // cluster LOD alpha tested triangles: 0 the texture's alpha test, 1 the baked coverage as probability (dithered), 2 opaque where coverage is half or more; used at load
            UINT                         clusterInstanceMaxClusters = 256; // cluster LOD: meshes of up to this many clusters (about 16k triangles) get moving-instance BLASes whether or not anything moves them yet
            float                        clusterJumpDistance = 16.f;  // cluster LOD: a camera move of more than this in one frame is a teleport: the cells are waited for and the probes cleared
            UINT                         clusterRebuildCooldown = 30; // cluster LOD: frames before a cell is rebuilt again only because an instance in it came to rest or left (those are traced as instances meanwhile)
            float                        clusterOwnSize = 8.f;       // cluster LOD: an instance this large or larger (its bounds' diameter, world units) has a BVH of its own in its object space; smaller ones are merged by grid cell
            float                        clusterCellSize = 64.f;     // cluster LOD: the grid the static scene's cut is split over, world units; a cell's BVH is rebuilt when its part of the cut changes
            UINT                         clusterArenaTris = 1000000; // cluster LOD: triangles the cells' arena has room for
            float                        instanceCullSize = 0.004f;  // software RT: instances whose bounds' radius is under this times their distance from the camera are skipped (lights excepted); 0: none
            UINT                         instCount = 0, instCulled = 0; // software RT: instances in the top level, and those culled this frame
            float                        instTopMs = 0.f, instStaticMs = 0.f; // CPU ms: the top level's per frame update, its static build
            bool                         clusterInstanceLod = true;  // moving instances trace a cluster LOD BLAS picked by distance
            bool                         swRayOrder = false;         // software probe rays traced in coherent caps of 32 directions (RTXGI_SW_RAY_ORDER)
            bool                         proxyRebake = false;        // rebake the proxy's vertex albedo every frame
            float                        proxyError = 0.05f;         // proxy build settings, from the config (used at load)
            float                        proxyRatio = 0.f;
            bool                         proxySloppy = false;
            bool                         proxyRebakeOnce = false;    // the UI's rebake button
            int                          rtDebugView = 0;            // 0: off, 1: albedo, 2: triangles, 3: sun shadow, 4/5: cluster LOD levels/clusters (the probe rays' scene)
            bool                         proxyBlueNoise = true;
            bool                         proxyBakeFootprint = true;  // vertex albedo bake quality (shader compile time)      // dithered alpha: blue noise thresholds (shader compile time)
            bool                         proxyAlphaDither = true;    // alpha tested proxy triangles: stochastic coverage (used at load)
            float                        proxyCull = 12.f;           // > 0: cull-only proxy, dropping pieces under this x the level error (used at load)
            UINT                         proxySourceTris = 0;        // for the UI
            UINT                         proxyTris = 0;
            UINT                         proxyLevelTris[6] = {};
            UINT                         proxyLevels = 0;
            int                          cascadeCount = 0;           // the DDGI cascades the proxy levels follow (used at load)
            float                        cascadeSpacing = 2.f;
            int                          cascadeCounts[3] = { 16, 8, 16 };
            float                        cascadeAnchor[3] = {};      // the cascades' centre, every frame
        };

        struct RenderTargets
        {
            // GBuffer Textures
            ID3D12Resource*              GBufferA = nullptr;  // RGB: Albedo, A: Primary Ray Hit Flag
            ID3D12Resource*              GBufferB = nullptr;  // XYZ: World Position, W: Primary Ray Hit Distance
            ID3D12Resource*              GBufferC = nullptr;  // XYZ: Normal, W: unused
            ID3D12Resource*              GBufferD = nullptr;  // RGB: Direct Diffuse, A: unused
        };

        struct Resources
        {
            // Root Constants
            GlobalConstants                        constants = {};

            // Descriptor Heaps
            ID3D12DescriptorHeap*                  rtvDescHeap = nullptr;
            ID3D12DescriptorHeap*                  srvDescHeap = nullptr;
            ID3D12DescriptorHeap*                  samplerDescHeap = nullptr;

            D3D12_CPU_DESCRIPTOR_HANDLE            rtvDescHeapStart = { 0 };
            D3D12_CPU_DESCRIPTOR_HANDLE            srvDescHeapStart = { 0 };
            D3D12_CPU_DESCRIPTOR_HANDLE            samplerDescHeapStart = { 0 };

            UINT                                   rtvDescHeapEntrySize = 0;
            UINT                                   srvDescHeapEntrySize = 0;
            UINT                                   samplerDescHeapEntrySize = 0;

            // Performance Queries
            ID3D12QueryHeap*                       timestampHeap = nullptr;
            ID3D12Resource*                        timestamps = nullptr;
            UINT64                                 timestampFrequency = 0;

            // Root signature (bindless resource access)
            ID3D12RootSignature*                   rootSignature = nullptr;

            // Constant Buffers
            ID3D12Resource*                        cameraCB = nullptr;
            UINT8*                                 cameraCBPtr = nullptr;

            // Structured Buffers
            ID3D12Resource*                        lightsSTB = nullptr;
            ID3D12Resource*                        lightsSTBUpload = nullptr;
            ID3D12Resource*                        materialsSTB = nullptr;
            ID3D12Resource*                        materialsSTBUpload = nullptr;

            UINT8*                                 lightsSTBPtr = nullptr;
            UINT8*                                 materialsSTBPtr = nullptr;

            // ByteAddress Buffers
            ID3D12Resource*                        meshOffsetsRB = nullptr;
            ID3D12Resource*                        meshOffsetsRBUpload = nullptr;
            UINT8*                                 meshOffsetsRBPtr = nullptr;

            ID3D12Resource*                        geometryDataRB = nullptr;
            ID3D12Resource*                        geometryDataRBUpload = nullptr;
            UINT8*                                 geometryDataRBPtr = nullptr;

            // Shared Render Targets
            RenderTargets                          rt;

            // Scene Geometry
            std::vector<ID3D12Resource*>           sceneIBs;
            std::vector<ID3D12Resource*>           sceneIBUploadBuffers;
            std::vector<D3D12_INDEX_BUFFER_VIEW>   sceneIBViews;
            std::vector<ID3D12Resource*>           sceneVBs;
            std::vector<ID3D12Resource*>           sceneVBUploadBuffers;
            std::vector<D3D12_VERTEX_BUFFER_VIEW>  sceneVBViews;

            // Scene Ray Tracing Acceleration Structures
            std::vector<AccelerationStructure>     blas;
            AccelerationStructure                  tlas;

            // Software ray tracing: a TinyBVH CWBVH8 over the scene's world space triangles (see SoftwareRT_D3D12.cpp)
            ID3D12Resource*                        swNodes = nullptr;
            ID3D12Resource*                        swNodesUpload = nullptr;
            ID3D12Resource*                        swTris = nullptr;
            ID3D12Resource*                        swTrisUpload = nullptr;
            UINT                                   swNodesIndex = 0;      // ByteAddrBuffer[] indices
            UINT                                   swTrisIndex = 0;
            UINT                                   swRootParamIndex = 0;  // root constants at (b0, space2)
            UINT                                   swFixedSlot = 0;       // descriptor heap slot of the SW_FIXED_SLOTS
            UINT                                   swVoxelCacheParamIndex = 0; // root UAV at (u0, space3): the proxy bake's vertices
            UINT                                   swNumTriangles = 0;
            UINT                                   swNumTriSlots = 0;      // triangles in the CWBVH8 triangle buffer (3 float4 each)

            // Software ray tracing proxy (SoftwareRT_D3D12.cpp): a level per DDGI cascade, each the scene simplified
            // with meshoptimizer to an error in step with its cascade's probe spacing, with vertices the GPU bakes albedo
            // into (shaders/ProxyBakeRGS.hlsl). One CWBVH8 holds each level's triangles in its clipmap shell (LOD by
            // distance from the cascades' centre), rebuilt in the background as they scroll, in two sets that take
            // turns. From ByteAddrBuffer[swProxyRootIndex]: set A nodes, triangles, set B nodes, triangles, then per
            // level (3 slots): vertices, indices, one unused.
            SoftwareProxyLevel                     swProxy[SW_PROXY_MAX_LEVELS];
            UINT                                   swProxyNumLevels = 0;
            UINT                                   swProxyRootSlot = 0;       // descriptor heap slot
            UINT                                   swProxyRootIndex = 0;      // ByteAddrBuffer[] index
            UINT                                   swProxyNodesIndex = 0;     // the live BVH set's, packed (SWPackNodes)
            ID3D12Resource*                        swProxyBVH[2][2] = {};     // [set][nodes, triangles]
            ID3D12Resource*                        swProxyBVHUploads[2][2] = {};
            UINT                                   swProxySet = 0;            // the live set
            UINT                                   swProxySwapFrame = 0;
            int                                    swProxyPendingSet = -1;    // uploaded this frame, live from the next
            UINT                                   swProxySourceTris = 0;
            // Moving instances (SoftwareRT_D3D12.cpp): a CWBVH8 per mesh in object space, and a top level BVH over the
            // instances, rebuilt every frame from their transforms
            ID3D12Resource*                        swInstNodes = nullptr;
            ID3D12Resource*                        swInstNodesUpload = nullptr;
            ID3D12Resource*                        swInstTris = nullptr;
            ID3D12Resource*                        swInstTrisUpload = nullptr;
            ID3D12Resource*                        swInstTop = nullptr;
            ID3D12Resource*                        swInstTopUpload = nullptr;   // a slice per frame in flight
            ID3D12Resource*                        swInstTopInit = nullptr;     // the zeros it starts from
            UINT8*                                 swInstTopPtr = nullptr;
            std::vector<UINT>                      swInstMeshRoot;              // per mesh: its BLAS root node (~0u: none)
            bool                                   swInstStaticDirty = false;   // set when the instances that stay put change: their top level is rebuilt
            UINT                                   swInstCount = 0, swInstCulled = 0;
            float                                  swInstTopMs = 0.f, swInstStaticMs = 0.f; // CPU time: the per frame update, the static build
            // Cluster LOD for moving instances: per mesh, BLASes over uniform cuts of its DAG at rising errors (in the
            // cluster BVH's buffers), one picked per instance every frame from its distance (ClusterBVH_D3D12.cpp)
            std::vector<std::vector<float>>        swClusterLodErrors;
            std::vector<std::vector<UINT>>         swClusterLodRoots;
            std::vector<std::vector<UINT>>         swClusterLodTris;
            std::vector<SWDynamicDraw>             swDynamicDraws;
            // Cluster LOD (ClusterBVH_D3D12.cpp): the moving instances' LOD BLASes (nodes, triangles), the cluster
            // triangles' vertex indices and the cluster records; and one BVH over a LOD cut, built on a worker thread
            ID3D12Resource*                        swClusterBuffers[4] = {};   // nodes, triangles, indices, records
            ID3D12Resource*                        swClusterUploads[4] = {};
            ID3D12Resource*                        swClusterAttr = nullptr;     // each cluster triangle's baked albedo, coverage, emissive and normals (ClusterBakeRGS.hlsl)
            ID3D12Resource*                        swClusterAttrUpload = nullptr;
            UINT                                   swClusterAttrTris = 0;
            UINT                                   swClusterAttrVerts = 0;      // the shared vertices the bake runs over (a thread each)
            bool                                   swClusterAttrBaked = false;
            UINT                                   swClusterAttrRow = 0;       // its next row of vertices (a row a frame)
            UINT                                   swClusterLeaves = 0;         // the live cut's clusters
            // RTXGI_SW_STATS=1: the probe trace's work per frame (SW_RAY_STATS in SoftwareRayGen.hlsl): traces, nodes,
            // triangles, cell entries, top level nodes; cleared before the trace, read back two frames later
            bool                                   swRayStats = false;
            ID3D12Resource*                        swRayStatsBuffer = nullptr;
            ID3D12Resource*                        swRayStatsZero = nullptr;
            bool                                   swPersistent = false;        // cluster LOD probe rays by persistent threads (SoftwareRayGen.hlsl; RTXGI_SW_PERSISTENT=0: off)
            ID3D12Resource*                        swPersistentCounter = nullptr; // its ray counters, 256 bytes a (volume, repeat) slot
            ID3D12Resource*                        swPersistentZero = nullptr;
            ID3D12Resource*                        swProbeListUpload = nullptr;  // RTXGI_SW_PROBE_LIST: the counters with each volume's scheduled probes, a slot a frame
            UINT8*                                 swProbeListPtr = nullptr;
            ID3D12Resource*                        swRayStatsReadback[MAX_FRAMES_IN_FLIGHT] = {};
            uint64_t                               swRayStatsWindow[6] = {};    // summed over the log window: the 5 counters and the frames
            uint64_t                               swRayStatsRays = 0;          // probe rays traced, over the window
            ID3D12PipelineState*                   swProxyWeldPSO[3] = {};      // the bake's shared point passes (owned by DDGI)
            // Voxel clipmap (prototype, UpdateSoftwareVoxels): one buffer (shaders/include/SWVoxel.hlsl), its header written
            // from an upload slice per frame in flight; a level per cascade, rebuilt when its window moves
            ID3D12Resource*                        swVoxels = nullptr;
            ID3D12Resource*                        swSweepHits = nullptr;      // the sparse line sweep's hits: per (volume, ray, probe) a key (ProbeTraceRGS.hlsl)
            ID3D12Resource*                        swC0 = nullptr;             // RTXGI_SW_C0_TEST: cascade 0 by sweep vs march (ProbeTraceRGS.hlsl's C0*)
            ID3D12Resource*                        swSrc = nullptr;            // RTXGI_SRC: split radiance cascades (SplitRC.hlsl)
            ID3D12Resource*                        swSrcArgs = nullptr;        // its indirect dispatches' sizes (SrcArgs, copied)
            ID3D12CommandSignature*                swSrcDispatchSig = nullptr;
            ID3D12Resource*                        swSrcReadback[MAX_FRAMES_IN_FLIGHT] = {};
            uint64_t                               swSrcWindow[8] = {};        // its counts summed over the log window (failed inserts, live probes per cascade; frames at [7])
            ID3D12Resource*                        swC0Readback[MAX_FRAMES_IN_FLIGHT] = {};
            uint64_t                               swC0Window[20] = {};         // (agreement bins summed, then the frames)
            ID3D12Resource*                        swVoxelUpload = nullptr;
            UINT8*                                 swVoxelUploadPtr = nullptr;
            int                                    swVoxelOrigin[8][3] = {};
            float                                  swVoxelSize[8] = {};
            UINT                                   swVoxelLevels = 0;
            UINT                                   swVoxelBuilds = 0;            // level builds since the log last took it
            UINT                                   swVoxelInjectCursor = 0;      // the sun visibility's round robin (a level's eighth a frame)
            float                                  swVoxelEye[3] = {};           // the camera, for the windows
            ID3D12PipelineState*                   swVoxelPSO[15] = {};           // (7: VoxelBrickGauss, 8: VoxelNeighbours) build, resolve, distances x, y, z, sun visibility, build from the cells (owned by DDGI)
            // Cluster LOD's cells (ClusterBVH_D3D12.cpp): an arena of (nodes, triangles) their BVHs are copied into
            ID3D12Resource*                        swClusterArena[2] = {};
            std::vector<SWClusterCell>             swClusterCells;                  // the live cells, for the top level (UpdateSoftwareInstances)
            ID3D12Resource*                        swClusterTriCluster = nullptr;   // each cluster tri's cluster (debug views)
            ID3D12Resource*                        swClusterTriClusterUpload = nullptr;
            bool                                   swClusterFlatLive = false;       // a first snapshot is up
            UINT                                   swClusterFlatNodesIndex = 0;     // the arena's, packed (SWPackNodes)
            UINT                                   swClusterFlatTris = 0;           // the live cells' triangles
            UINT                                   swClusterCellsBuilt = 0;         // cells the last snapshot rebuilt
            double                                 swClusterFlatMs = 0.0;           // the last snapshot, on the workers: all of it
            // Since the log's last line (main.cpp resets them): snapshots applied, their slowest, the cells they rebuilt,
            // the bytes they copied to the GPU, the slowest apply on the frame thread, entries dropped (SW_CELL_MAX)
            // Per scene instance, 2 words: the id of the live cell build that holds it, and the instance's version in
            // that build (ApplyClusterSnapshot). The cells are a cache: an instance whose version has moved on (it
            // moves, was streamed out, or rests somewhere new) is skipped in them by the rays, at once.
            std::vector<UINT>                      swClusterInstLive;
            UINT                                   swClusterWinDeferred = 0;
            double                                 swPhaseMs[3] = {};         // this frame's UpdateClusterCells: statics, snapshot launch and apply, stale check (RTXGI_LOG_SLOW)
            double                                 swFrameCpuMaxMs = 0.0, swFrameCpuSumMs = 0.0; // the frame thread's time in UpdateClusterCells + UpdateSoftwareInstances, since the log's last line
            UINT                                   swFrameCpuCount = 0;
            UINT                                   swClusterWinFailed = 0;          // cell builds that found no room (arena or SW_CELL_MAX): retried
            UINT                                   swClusterLiveEpoch = 0;          // counts the changes to swClusterInstLive (a snapshot applied, a scene loaded)
            UINT                                   swLiveOmitted = 0;               // references past SW_LIVE_MAX: in no cell, not traced
            UINT                                   swInstOmitted = 0;               // moving or waiting instances past SW_INSTANCE_MAX, or references past SW_LIVE_MAX: not traced
            bool                                   swWorldChanged = false;          // set by the application: the world is another one from this frame (as a teleport, whatever the camera did)
            bool                                   swClusterJumped = false;         // a teleport's cut is up: the cascades snap to the camera and the probes are cleared
            bool                                   swClusterJumpPending = false;    // the camera jumped and its cut is not up yet: the cascades stay where they were
            float                                  swClusterEye[3] = { 0.f, 0.f, 0.f }; // the point the cells' cut and culls were last started for
            UINT                                   swClusterWinSnapshots = 0, swClusterWinCells = 0, swClusterDropped = 0;
            double                                 swClusterWinMaxMs = 0.0, swClusterWinApplyMaxMs = 0.0;
            UINT64                                 swClusterWinBytes = 0;
            double                                 swClusterSelectMs = 0.0;         // of which selecting the cut
            UINT                                   swProxyState = 0;          // 0: to bake, 1: reading back, 3: first BVH on a worker, 2: ready, 4: failed
            UINT                                   swProxyBakeLevel = 0;      // while baking (state 0): the level being baked
            UINT                                   swProxyBakeTri = 0;        // and its next triangle (SW_PROXY_BAKE_CHUNK a frame)
            UINT                                   swProxyReadbackFrame = 0;

            // The static scene's bounds
            SoftwareRTGeometry                     swGeometry;

            // Scene textures
            std::vector<ID3D12Resource*>           sceneTextures;
            std::vector<ID3D12Resource*>           sceneTextureUploadBuffers;

            // Additional textures
            std::vector<ID3D12Resource*>           textures;
            std::vector<ID3D12Resource*>           textureUploadBuffers;
        };

        ID3D12RootSignature* CreateRootSignature(Globals& d3d, const D3D12_ROOT_SIGNATURE_DESC& desc);
        bool CreateBuffer(Globals& d3d, const BufferDesc& info, ID3D12Resource** ppResource);
        bool CreateVertexBuffer(Globals& d3d, const Scenes::Mesh& mesh, ID3D12Resource** device, ID3D12Resource** upload, D3D12_VERTEX_BUFFER_VIEW& view);
        bool CreateIndexBuffer(Globals& d3d, const Scenes::Mesh& mesh, ID3D12Resource** device, ID3D12Resource** upload, D3D12_INDEX_BUFFER_VIEW& view);
        bool CreateTexture(Globals& d3d, const TextureDesc& info, ID3D12Resource** resource);

        // Software ray tracing (SoftwareRT_D3D12.cpp, shaders/SoftwareRayGen.hlsl)
        bool CreateSoftwareRT(Globals& d3d, Resources& resources, const Scenes::Scene& scene, std::ofstream& log);
        void CleanupSoftwareRT(Resources& resources);
        void UpdateSoftwareInstances(Globals& d3d, Resources& resources, const Scenes::Scene& scene); // the moving instances' top level, every frame
        void CreateRawSRV(Globals& d3d, Resources& resources, ID3D12Resource* buffer, UINT heapSlot); // one more raw view of a buffer
        bool CreateRawBuffer(Globals& d3d, Resources& resources, const void* data, UINT dataSize, UINT heapSlot, ID3D12Resource** buffer, ID3D12Resource** upload, D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE);
        void BakeClusterAttributes(Globals& d3d, Resources& resources, ID3D12PipelineState* pso); // once, before the first cluster LOD trace
        bool CreateClusterBVH(Globals& d3d, Resources& resources, const Scenes::Scene& scene, std::ofstream& log);
        void UpdateClusterStatics(Resources& resources, const Scenes::Scene& scene); // the instances at rest, when their set changed
        // Every frame, before the top level is written: the instances at rest, the cells' snapshots (started,
        // published; waited for at the first and after a camera jump), and which cells hold a changed instance
        void UpdateClusterCells(Globals& d3d, Resources& resources, const Scenes::Scene& scene);
        // Whether an instance can be traced as an instance of its own: its mesh has moving-instance BLASes
        // A live word of an instance that the last snapshot left out for its size from the camera: no cell holds it,
        // and it is not traced as an instance either. (No cell build has this id.)
        const UINT SW_LIVE_CULLED = 0xFFFFFFFFu;
        inline bool SWCanInstance(const Resources& resources, const Scenes::MeshInstance& instance)
        {
            const size_t m = static_cast<size_t>(instance.meshIndex);
            return instance.dynamic && m < resources.swInstMeshRoot.size() && resources.swInstMeshRoot[m] != ~0u &&
                   m < resources.swClusterLodRoots.size() && !resources.swClusterLodRoots[m].empty();
        }
        // The live cell build that holds a scene instance (0: none; its triangles in any cell are skipped). One that
        // can be traced as an instance is held only as it is now (at rest, same version). One that cannot stays as
        // its cell has it until a rebuild replaces it: late rather than gone.
        inline UINT SWLiveCell(const Resources& resources, const Scenes::Scene& scene, UINT i)
        {
            if (2 * static_cast<size_t>(i) + 1 >= resources.swClusterInstLive.size()) return 0u;
            const Scenes::MeshInstance& instance = scene.instances[i];
            const UINT id = resources.swClusterInstLive[2 * i];
            if (!instance.present || id == 0u) return 0u;
            if (!SWCanInstance(resources, instance)) return id;
            return (!instance.moving && resources.swClusterInstLive[2 * i + 1] == instance.version) ? id : 0u;
        }
        bool UpdateClusterSingleBVH(Globals& d3d, Resources& resources, const float cameraPosition[3], float errorThreshold, std::ofstream& log); // true: one is live
        void ReportDeviceRemoved(Globals& d3d); // RTXGI_D3D12_DEBUG: DRED's account of a device removal, to d3d12-debug.txt
        void CleanupClusterBVH(Resources& resources);
        bool CreateSoftwareRayGenPSO(Globals& d3d, Resources& resources, const Shaders::ShaderRTPipeline& rt, UINT groupX, UINT groupY, Shaders::ShaderProgram& cs, ID3D12PipelineState** pso,
            const std::vector<std::pair<std::wstring, std::wstring>>& extraDefines = {});
        bool CreateSoftwareRayGenPSO(Globals& d3d, Resources& resources, const Shaders::ShaderProgram& definesFrom,
            const std::wstring& rgsFile, const std::wstring& rayGen, const std::wstring& chs, const std::wstring& ahs, const std::wstring& miss,
            UINT groupX, UINT groupY, Shaders::ShaderProgram& cs, ID3D12PipelineState** pso,
            const std::vector<std::pair<std::wstring, std::wstring>>& extraDefines = {});
        void DispatchSoftwareRays(Globals& d3d, Resources& resources, ID3D12PipelineState* pso, UINT width, UINT height, UINT depth, UINT groupX, UINT groupY, UINT nodesIndex = 0xFFFFFFFFu);
        void BakeSoftwareProxy(Globals& d3d, Resources& resources, ID3D12PipelineState* pso, UINT firstLevel = 0, UINT numLevels = 0xFFFFFFFFu, UINT firstTri = 0, UINT numTris = 0xFFFFFFFFu);
        void UpdateSoftwareVoxels(Globals& d3d, Resources& resources, const float* spacings, UINT numLevels); // the voxel clipmap: windows, header, levels rebuilt
        static const UINT SW_PROXY_BAKE_ROW = 16384;       // the proxy bake's triangles per dispatch row
        static const UINT SW_PROXY_BAKE_CHUNK = 16384;     // and per frame while loading (a multiple of the row)
        bool UpdateSoftwareProxy(Globals& d3d, Resources& resources, ID3D12PipelineState* bakePSO, std::ofstream& log);
        // SWConst.nodesIndex with a proxy level and the BVH set B in its high bits (SoftwareRayGen.hlsl); 'clear' is unused
        inline UINT SWPackNodes(UINT nodesIndex, UINT level, bool clear = false, bool setB = false) { return nodesIndex | (level << 24) | (setB ? 0x40000000u : 0u) | (clear ? 0x80000000u : 0u); }

        bool CreateRasterPSO(
            ID3D12Device* device,
            ID3D12RootSignature* rootSignature,
            const Shaders::ShaderPipeline& shaders,
            const RasterDesc& desc,
            ID3D12PipelineState** pso);

        bool CreateComputePSO(ID3D12Device* device, ID3D12RootSignature* rootSignature, const Shaders::ShaderProgram& shader, ID3D12PipelineState** pso);

        bool CreateRayTracingPSO(
            ID3D12Device5* device,
            ID3D12RootSignature* rootSignature,
            const Shaders::ShaderRTPipeline& shaders,
            ID3D12StateObject** rtpso,
            ID3D12StateObjectProperties** rtpsoProps);

        bool WriteResourceToDisk(Globals& d3d, std::string file, ID3D12Resource* pResource, D3D12_RESOURCE_STATES state);

        namespace SamplerHeapOffsets
        {
            const int BILINEAR_WRAP = 0;                                            // 0: bilinear filter, repeat
            const int POINT_CLAMP = BILINEAR_WRAP + 1;                              // 1: point (nearest neighbor) filter, clamp
            const int ANISO = POINT_CLAMP + 1;                                      // 2: anisotropic filter, repeat
        }

        namespace DescriptorHeapOffsets
        {
            // Constant Buffer Views
            const int CBV_CAMERA = 0;                                               //   0:   1 CBV for the camera constant buffer

            // Structured Buffers
            const int STB_LIGHTS = CBV_CAMERA + 1;                                  //   1:   1 SRV for the lights structured buffer
            const int STB_MATERIALS = STB_LIGHTS + 1;                               //   2:   1 SRV for the materials structured buffer
            const int STB_TLAS_INSTANCES = STB_MATERIALS + 1;                       //   3:   1 SRV for the Scene TLAS instance descriptors structured buffer
            const int STB_DDGI_VOLUME_CONSTS = STB_TLAS_INSTANCES + 1;              //   4:   1 SRV for DDGIVolume constants structured buffers
            const int STB_DDGI_VOLUME_RESOURCE_INDICES = STB_DDGI_VOLUME_CONSTS + 1;//   5:   1 SRV for DDGIVolume resource indices structured buffers

            // Unordered Access Views
            const int UAV_START = STB_DDGI_VOLUME_RESOURCE_INDICES + 1;             //   6:   UAV Start

            // RW Structured Buffers
            const int UAV_STB_TLAS_INSTANCES = UAV_START;                           //   6:   1 UAV for the Scene TLAS instance descriptors structured buffer

            // Texture2D UAV
            const int UAV_TEX2D_START = UAV_STB_TLAS_INSTANCES + 1;                 //   7:   RWTexture2D UAV Start
            const int UAV_PT_OUTPUT = UAV_TEX2D_START;                              //   7:   1 UAV for the Path Tracer Output RWTexture
            const int UAV_PT_ACCUMULATION = UAV_PT_OUTPUT + 1;                      //   8    1 UAV for the Path Tracer Accumulation RWTexture
            const int UAV_GBUFFERA = UAV_PT_ACCUMULATION + 1;                       //   9:   1 UAV for the GBufferA RWTexture
            const int UAV_GBUFFERB = UAV_GBUFFERA + 1;                              //  10:   1 UAV for the GBufferB RWTexture
            const int UAV_GBUFFERC = UAV_GBUFFERB + 1;                              //  11:   1 UAV for the GBufferC RWTexture
            const int UAV_GBUFFERD = UAV_GBUFFERC + 1;                              //  12:   1 UAV for the GBufferD RWTexture
            const int UAV_RTAO_OUTPUT = UAV_GBUFFERD + 1;                           //  13:   1 UAV for the RTAO Output RWTexture
            const int UAV_RTAO_RAW = UAV_RTAO_OUTPUT + 1;                           //  14:   1 UAV for the RTAO Raw RWTexture
            const int UAV_DDGI_OUTPUT = UAV_RTAO_RAW + 1;                           //  15:   1 UAV for the DDGI RWTexture

            // Texture2DArray UAV
            const int UAV_TEX2DARRAY_START = UAV_DDGI_OUTPUT + 1;                   //  16:   RWTexture2DArray UAV Start
            const int UAV_DDGI_VOLUME_TEX2DARRAY = UAV_TEX2DARRAY_START;            //  16:   36 UAV, 6 for each DDGIVolume (RayData, Irradiance, Distance, Probe Data, Variability, VariabilityAverage)

            // Shader Resource Views                                                //  52:   SRV Start
            const int SRV_START = UAV_DDGI_VOLUME_TEX2DARRAY + (rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors() * MAX_DDGIVOLUMES);

            // RaytracingAccelerationStructure SRV
            const int SRV_TLAS_START = SRV_START;                                   //  52:   TLAS SRV Start
            const int SRV_SCENE_TLAS = SRV_TLAS_START;                              //  52:   1 SRV for the Scene TLAS
            const int SRV_DDGI_PROBE_VIS_TLAS = SRV_SCENE_TLAS + 1;                 //  53:   1 SRV for the DDGI Probe Vis TLAS

            // Texture2D SRV
            const int SRV_TEX2D_START = SRV_TLAS_START + MAX_TLAS;                  //  54:   Texture2D SRV Start
            const int SRV_BLUE_NOISE = SRV_TEX2D_START;                             //  54:   1 SRV for the Blue Noise Texture
            const int SRV_IMGUI_FONTS = SRV_BLUE_NOISE + 1;                         //  55:   1 SRV for the ImGui Font Texture
            const int SRV_SCENE_TEXTURES = SRV_IMGUI_FONTS + 1;                     //  56: 300 SRV (max), 1 SRV for each Material Texture

            // Texture2DArray SRV
            const int SRV_TEX2DARRAY_START = SRV_SCENE_TEXTURES + MAX_TEXTURES;     // 356:   Texture2DArray SRV Start
            const int SRV_DDGI_VOLUME_TEX2DARRAY = SRV_TEX2DARRAY_START;            // 356:  36 SRV, 6 for each DDGIVolume (RayData, Irradiance, Distance, Probe Data, Variability, Variability Average)

            // ByteAddressBuffer SRV                                                // 392:   ByteAddressBuffer SRV Start
            const int SRV_BYTEADDRESS_START = SRV_TEX2DARRAY_START + (rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors() * MAX_DDGIVOLUMES);
            const int SRV_SPHERE_INDICES = SRV_BYTEADDRESS_START;                   // 392:  1 SRV for DDGI Probe Vis Sphere Index Buffer
            const int SRV_SPHERE_VERTICES = SRV_SPHERE_INDICES + 1;                 // 393:  1 SRV for DDGI Probe Vis Sphere Vertex Buffer
            const int SRV_MESH_OFFSETS = SRV_SPHERE_VERTICES + 1;                   // 394:  1 SRV for Mesh Offsets in the Geometry Data Buffer
            const int SRV_GEOMETRY_DATA = SRV_MESH_OFFSETS + 1;                     // 395:  1 SRV for Geometry (Mesh Primitive) Data
            const int SRV_INDICES = SRV_GEOMETRY_DATA + 1;                          // 396:  n SRV for Mesh Index Buffers
            const int SRV_VERTICES = SRV_INDICES + 1;                               // 397:  n SRV for Mesh Vertex Buffers
        };
    }

    using Globals = Graphics::D3D12::Globals;
    using GlobalResources = Graphics::D3D12::Resources;

}
