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

#include "Graphics.h"
#include <rtxgi/ddgi/gfx/DDGIVolume_D3D12.h>
#include <deque>

namespace Graphics
{
    namespace D3D12
    {
        namespace DDGI
        {
            struct Resources
            {
                // Textures
                ID3D12Resource*              output = nullptr;

                // Shaders
                Shaders::ShaderRTPipeline    rtShaders;
                Shaders::ShaderProgram       indirectCS;
                Shaders::ShaderProgram       indirectFillCS[2];    // RTXGI_GATHER_SPARSE: its fill-in and finishing passes

                // Ray Tracing
                ID3D12Resource*              shaderTable = nullptr;
                ID3D12Resource*              shaderTableUpload = nullptr;

                // Pipeline State Objects
                ID3D12StateObject*           rtpso = nullptr;
                Shaders::ShaderProgram       swCS;            // software ray tracing
                ID3D12PipelineState*         swPSO = nullptr;
                Shaders::ShaderProgram       swClusterFlatCS;           // probe rays on the cluster LOD cut's one BVH
                ID3D12PipelineState*         swClusterFlatPSO = nullptr;
                Shaders::ShaderProgram       swSweepCS[20];              // the sparse line sweep, its results' clear (ProbeTraceRGS.hlsl, RTXGI_SW_VOXEL_SWEEP)
                ID3D12PipelineState*         swSweepPSO[20] = {};
                bool                         srcRequested = false;      // the config's ddgi.splitRC, a frame (Update)
                bool                         srcAvailable = false;      // its shaders compiled (the voxel sweep is on)
                bool                         srcCatchUp = true;         // the config's ddgi.srcCatchUp
                bool                         srcActive = false;         // RTXGI_SRC: split radiance cascades this frame (SplitRC.hlsl) in place of the volumes
                Shaders::ShaderProgram       swProxyCS;       // software probe trace against the simplified proxy
                ID3D12PipelineState*         swProxyPSO = nullptr;
                Shaders::ShaderProgram       proxyBakeCS;     // the proxy's vertex albedo bake (ProxyBakeRGS.hlsl)
                ID3D12PipelineState*         proxyBakePSO = nullptr;
                Shaders::ShaderProgram       clusterBakeCS;   // cluster LOD's triangle attribute bake (ClusterBakeRGS.hlsl)
                ID3D12PipelineState*         clusterBakePSO = nullptr;
                Shaders::ShaderProgram       proxyWeldCS[3];  // its shared points: cleared, summed, written (ProxyWeldClear, ProxyWeld, ProxyWeldApply)
                ID3D12PipelineState*         proxyWeldPSO[3] = {};
                Shaders::ShaderProgram       voxelCS[15];      // the voxel clipmap: build, resolve, distances x y z, sun visibility, build from the cells (VoxelizeRGS.hlsl)
                ID3D12PipelineState*         voxelPSO[15] = {};
                std::ofstream*               log = nullptr;
                DirectX::XMFLOAT3            brixCenter = { 0.f, 0.f, 0.f }; // the camera (the cascades' centre)
                ID3D12StateObjectProperties* rtpsoInfo = nullptr;
                ID3D12PipelineState*         indirectPSO = nullptr;
                ID3D12PipelineState*         indirectFillPSO[2] = {};

                // Shader Table
                UINT                         shaderTableSize = 0;
                UINT                         shaderTableRecordSize = 0;
                UINT                         shaderTableMissTableSize = 0;
                UINT                         shaderTableHitGroupTableSize = 0;

                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableRGSStartAddress = 0;
                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableMissTableStartAddress = 0;
                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableHitGroupTableStartAddress = 0;

                // DDGI
                std::vector<rtxgi::DDGIVolumeDesc> volumeDescs;
                std::vector<rtxgi::DDGIVolumeBase*> volumes;
                std::vector<rtxgi::d3d12::DDGIVolume*> selectedVolumes;
                bool cascades = false;   // the volumes are camera-centred cascades, finest first (Configs::DDGI)

                ID3D12DescriptorHeap*        rtvDescriptorHeap = nullptr;

                ID3D12Resource*              volumeResourceIndicesSTB = nullptr;
                ID3D12Resource*              volumeResourceIndicesSTBUpload = nullptr;
                UINT                         volumeResourceIndicesSTBSizeInBytes = 0;

                ID3D12Resource*              volumeConstantsSTB = nullptr;
                ID3D12Resource*              volumeConstantsSTBUpload = nullptr;
                UINT                         volumeConstantsSTBSizeInBytes = 0;

                // Variability Tracking
                std::vector<uint32_t>        numVolumeVariabilitySamples;

                // Assassin's Creed style probe updates (Configs::DDGI::acProbeUpdates): a volume's schedule, its
                // hit cache, and what the CPU keeps to choose the probes (indexed as the volumes)
                struct ProbeSchedule
                {
                    ID3D12Resource*          schedule = nullptr;   // a texel a probe: x mode (RTXGI_DDGI_PROBE_SCHEDULE_*), y rotation generation
                    ID3D12Resource*          hitCache[2] = {};     // the traced rays' hits (ProbeTraceRGS.hlsl)
                    ID3D12Resource*          blendPrev = nullptr;  // incremental blend: a traced ray's value before its trace (the hit cache's index + 2)
                    ID3D12Resource*          blendSum[2] = {};     // incremental blend: the irradiance and distance texels' ray sums (+ 3, + 4)
                    ID3D12Resource*          upload = nullptr;     // the schedule's texels, a slot per frame in flight
                    UINT8*                   uploadPtr = nullptr;
                    UINT64                   uploadSlotBytes = 0;
                    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> footprints; // a slice each, in a slot
                    UINT                     width = 0, height = 0, slices = 0;
                    UINT                     scheduleIndex = 0, hitCacheIndex = 0; // in the bindless texture array range
                    std::vector<uint32_t>    generation;           // a probe's traces so far: its rays' rotation
                    std::vector<uint8_t>     cached;               // its hits are cached (a lighting only update can use them)
                    std::vector<uint8_t>     pending;              // its traces left as a new probe (it waits in the queue)
                    std::vector<uint8_t>     mode;                 // this frame's
                    std::vector<float>       history;              // this frame's history weight for a new probe (-1: by its frames)
                    std::vector<uint64_t>    lastUpdate;           // the frame it was last traced or lit (its hysteresis follows)
                    std::vector<uint32_t>    rpfTraces;            // rays per frame: its slices traced so far (its slice and cycle)
                    std::vector<uint32_t>    rpfSlice, rpfCycle;   // this frame's (a new probe: every slice, the last as its own)
                    rtxgi::float3            startOrigin = {};     // the volume's (effective) origin when the schedule started
                    rtxgi::int3              gridBase = {};        // grid coordinate 0's place, in cells from there, as last seen
                    uint64_t                 lastScroll = ~0ull;   // the frame it last scrolled (~0: never)
                    bool                     started = false;
                    std::deque<uint32_t>     queue;
                    bool                     copy = false;         // this frame's schedule waits to be copied
                };
                std::vector<ProbeSchedule>   probeSchedules;
                uint64_t                     acTraceCursor = 0;
                uint64_t                     acRelightCursor = 0;
                uint64_t                     acDynamicCursor = 0;
                uint32_t                     acRpfK = 0;           // rays per frame: a probe's rays a trace (from the ray budget)
                uint64_t                     acRpfCursor = 0;      // rays per frame, under the budget: the round robin's next probe  // the moving object served first (when the trace share runs out)
                UINT                         acDynamic = 0;        // this frame's probes traced for moving objects

                // RTXGI_PROBE_INSIDE=1: the finest volume's probes inside a moving object (their data read back each frame)
                struct InsideSlot
                {
                    ID3D12Resource*          readback = nullptr;
                    bool                     pending = false;
                    std::vector<rtxgi::AABB> bounds;
                    rtxgi::float3            origin = {}, spacing = {};
                    rtxgi::int3              counts = {}, offsets = {};
                };
                bool                         insideOn = false;
                std::vector<rtxgi::AABB>     frameBounds;          // this frame's moving boxes (from the config, in Update)
                InsideSlot                   inside[MAX_FRAMES_IN_FLIGHT];
                std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> insideFootprints;
                uint64_t                     insideFrames = 0;     // since the log last took them
                uint64_t                     insideActive = 0;     // active probes inside, summed over those frames
                uint64_t                     insideInactive = 0;
                UINT                         insideActiveMax = 0;
                // ... and from frame to frame: probes that moved (> 2 cm), moved straight back (opposite to their last
                // move), or changed state (the finest volume, all its probes)
                std::vector<float>           insidePrevOffset, insidePrevDelta, insidePrevState;
                rtxgi::int3                  insidePrevScroll = {};
                uint64_t                     insideMoved = 0, insideReversed = 0, insideFlipped = 0;
                uint64_t                     allInactive = 0; double allOffset = 0.0;  // (all the volume's probes: inactive, relocation offset (m), summed over reads)
                UINT                         acCounts[3] = {};     // this frame's new, traced and relit probes
                bool                         acActive = false;     // prioritised updates on this frame (every volume scheduled)
                UINT                         acRaysPerFrame = 0;   // ddgi.ac.raysPerFrame (0: off)
                uint64_t                     acRpfFrame = 0;       // the frame the schedule was made for (its slice: the trace's and the blend's)
                float                        rpfChangeThreshold = 0.f; // (the trace's compile: the change driven blend's threshold, 0 off)
                std::vector<UINT>            probeListCount;       // RTXGI_SW_PROBE_LIST: per volume, this frame's scheduled probes
                uint64_t                     acNewWindow = 0;      // new probe traces since the log last took it
                UINT                         worldChanges = 0;     // teleports and changes of world so far (the probes were started again)

                // Performance Stats
                Instrumentation::Stat*       cpuStat = nullptr;
                Instrumentation::Stat*       gpuStat = nullptr;

                Instrumentation::Stat*       classifyStat = nullptr;
                Instrumentation::Stat*       rtStat = nullptr;
                Instrumentation::Stat*       blendStat = nullptr;
                Instrumentation::Stat*       relocateStat = nullptr;
                Instrumentation::Stat*       lightingStat = nullptr;
                Instrumentation::Stat*       variabilityStat = nullptr;

                bool                         enabled = false;
            };
        }
    }

    namespace DDGI
    {
        using Resources = Graphics::D3D12::DDGI::Resources;
    }
}
