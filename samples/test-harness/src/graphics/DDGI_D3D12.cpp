/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#include "graphics/DDGI.h"
#include "graphics/DDGILattice.h"
#include <unordered_set>

#ifdef GFX_PERF_MARKERS
#include <pix.h>

#endif

using namespace rtxgi;
using namespace rtxgi::d3d12;

#if (RTXGI_DDGI_BINDLESS_RESOURCES && RTXGI_DDGI_RESOURCE_MANAGEMENT)
#error RTXGI SDK DDGI Managed Mode is not compatible with bindless resources!
#endif

// Proxy probe trace thread groups: 128 of a probe's rays per group (measured on Sponza at 256 rays: 32 wide ~17.3 ms,
// 64 ~17.2, 128 ~16.7, 256 ~16.9; 16 wide ~19.2)
static const UINT SW_PROXY_PROBE_GROUP = 128;

#include <algorithm>
#include <array>
#include <functional>
#include <DirectXPackedVector.h>

// Software probe rays in coherent order (SW_RAY_ORDER, ProbeTraceRGS.hlsl): a probe's ray directions are the SDK's
// spherical Fibonacci set, whose consecutive indices circle the sphere in a band of latitude; a wave of 32 of them
// goes every way around. This reorders them so that each wave traces a compact cap of 32 neighbouring directions
// (split the set in two along its widest axis, in multiples of 32, until each part is 32). The rotation each probe
// applies is rigid, so a cap stays a cap. Returns the table as an HLSL initializer: lane -> the SDK's ray index.
static std::wstring SWRayOrderTable(int numRays)
{
    std::vector<int> order(numRays);
    std::vector<std::array<float, 3>> dir(numRays);
    const float b = (std::sqrt(5.f) * 0.5f + 0.5f) - 1.f;
    for (int i = 0; i < numRays; i++)
    {
        // as RTXGISphericalFibonacci
        const float phi = 6.283185307f * (i * b - std::floor(i * b));
        const float cosTheta = 1.f - (2.f * i + 1.f) / numRays;
        const float sinTheta = std::sqrt((std::max)(0.f, 1.f - cosTheta * cosTheta));
        dir[i] = { std::cos(phi) * sinTheta, std::sin(phi) * sinTheta, cosTheta };
        order[i] = i;
    }
    std::function<void(int, int)> split = [&](int first, int count)
    {
        if (count <= 32) return;
        float lo[3] = { 2.f, 2.f, 2.f }, hi[3] = { -2.f, -2.f, -2.f };
        for (int k = first; k < first + count; k++)
            for (int a = 0; a < 3; a++) { lo[a] = (std::min)(lo[a], dir[order[k]][a]); hi[a] = (std::max)(hi[a], dir[order[k]][a]); }
        int axis = 0;
        for (int a = 1; a < 3; a++) if (hi[a] - lo[a] > hi[axis] - lo[axis]) axis = a;
        std::sort(order.begin() + first, order.begin() + first + count, [&](int x, int y) { return dir[x][axis] < dir[y][axis]; });
        const int left = ((count / 32) / 2) * 32 + ((count % 32) && (count / 32) % 2 ? 32 : 0);
        split(first, left);
        split(first + left, count - left);
    };
    split(0, numRays);
    std::wstring table = L"{";
    for (int i = 0; i < numRays; i++) table += std::to_wstring(order[i]) + (i + 1 < numRays ? L"," : L"}");
    return table;
}

namespace Graphics
{
    namespace D3D12
    {
        namespace DDGI
        {


            //----------------------------------------------------------------------------------------------------------
            // DDGIVolume Resource Creation Functions (Unmanaged Mode)
            //----------------------------------------------------------------------------------------------------------

            //----------------------------------------------------------------------------------------------------------
            // Assassin's Creed style probe updates (Configs::DDGI::acProbeUpdates)
            //----------------------------------------------------------------------------------------------------------

            // Must match RTXGI_DDGI_PROBE_SCHEDULE_* (rtxgi-sdk/shaders/ddgi/include/ProbeRayCommon.hlsl)
            enum EProbeSchedule : uint8_t { PROBE_SKIP = 0, PROBE_TRACE = 1, PROBE_RELIGHT = 2, PROBE_NEW = 3, PROBE_TRACE_ONLY = 4 /* traced, not blended this frame */ };

            /**
             * A volume's probe schedule (a texel a probe, as Probe Data), its ray hit cache (2 texture arrays, as Ray Data)
             * and the schedule's upload buffer, with their UAVs after the SDK's 6 of the volume (+6 the schedule, +7 and +8 the cache).
             */
            bool CreateProbeSchedule(Globals& d3d, Resources& resources, const DDGIVolumeDesc& volumeDesc, ID3D12DescriptorHeap* heap, UINT entrySize, std::ofstream& log)
            {
                if (resources.probeSchedules.size() <= volumeDesc.index) resources.probeSchedules.resize(volumeDesc.index + 1);
                Resources::ProbeSchedule& ps = resources.probeSchedules[volumeDesc.index];

                UINT width, height, slices;
                GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Data, width, height, slices);
                ps.width = width; ps.height = height; ps.slices = slices;
                TextureDesc scheduleDesc = { width, height, slices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                CHECK(CreateTexture(d3d, scheduleDesc, &ps.schedule), "create DDGIVolume probe schedule texture array!", log);

                UINT rayWidth, rayHeight, raySlices;
                GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::RayData, rayWidth, rayHeight, raySlices);
                for (UINT i = 0; i < 2; i++)
                {
                    TextureDesc hitDesc = { rayWidth, rayHeight, raySlices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                    CHECK(CreateTexture(d3d, hitDesc, &ps.hitCache[i]), "create DDGIVolume ray hit cache texture array!", log);
                }
                // The incremental blend (ProbeBlendingCS.hlsl, RTXGI_DDGI_BLEND_INCREMENTAL): the rays' values before their
                // trace, and the irradiance and distance texels' sums over the probe's rays
                UINT irrWidth, irrHeight, irrSlices, disWidth, disHeight, disSlices;
                GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Irradiance, irrWidth, irrHeight, irrSlices);
                GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Distance, disWidth, disHeight, disSlices);
                {
                    TextureDesc prevDesc = { rayWidth, rayHeight, raySlices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                    CHECK(CreateTexture(d3d, prevDesc, &ps.blendPrev), "create DDGIVolume blend previous rays texture array!", log);
                    TextureDesc irrDesc = { irrWidth, irrHeight, irrSlices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                    CHECK(CreateTexture(d3d, irrDesc, &ps.blendSum[0]), "create DDGIVolume irradiance blend sums texture array!", log);
                    TextureDesc disDesc = { disWidth, disHeight, disSlices, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                    CHECK(CreateTexture(d3d, disDesc, &ps.blendSum[1]), "create DDGIVolume distance blend sums texture array!", log);
                }

                D3D12_RESOURCE_DESC texDesc = {};
                texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                texDesc.Width = width;
                texDesc.Height = height;
                texDesc.DepthOrArraySize = static_cast<UINT16>(slices);
                texDesc.MipLevels = 1;
                texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                texDesc.SampleDesc.Count = 1;
                texDesc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
                ps.footprints.resize(slices);
                UINT64 total = 0;
                d3d.device->GetCopyableFootprints(&texDesc, 0, slices, 0, ps.footprints.data(), nullptr, nullptr, &total);
                ps.uploadSlotBytes = (total + 511) & ~511ull;
                BufferDesc uploadDesc = { ps.uploadSlotBytes * MAX_FRAMES_IN_FLIGHT, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, uploadDesc, &ps.upload), "create DDGIVolume probe schedule upload buffer!", log);
                D3D12_RANGE readRange = {};
                if (FAILED(ps.upload->Map(0, &readRange, reinterpret_cast<void**>(&ps.uploadPtr)))) return false;

                // The UAVs (bindless: relative to the RWTexture2DArray range)
                const UINT base = volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors() + 6;
                ps.scheduleIndex = base;
                ps.hitCacheIndex = base + 1;
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                uavDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                D3D12_CPU_DESCRIPTOR_HANDLE handle = rtxgi::HeapStartCPU(heap);
                handle.ptr += (DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + base) * entrySize;
                uavDesc.Texture2DArray.ArraySize = slices;
                d3d.device->CreateUnorderedAccessView(ps.schedule, nullptr, &uavDesc, handle);
                uavDesc.Texture2DArray.ArraySize = raySlices;
                for (UINT i = 0; i < 2; i++)
                {
                    handle.ptr += entrySize;
                    d3d.device->CreateUnorderedAccessView(ps.hitCache[i], nullptr, &uavDesc, handle);
                }
                handle.ptr += entrySize;
                d3d.device->CreateUnorderedAccessView(ps.blendPrev, nullptr, &uavDesc, handle);
                handle.ptr += entrySize;
                uavDesc.Texture2DArray.ArraySize = irrSlices;
                d3d.device->CreateUnorderedAccessView(ps.blendSum[0], nullptr, &uavDesc, handle);
                handle.ptr += entrySize;
                uavDesc.Texture2DArray.ArraySize = disSlices;
                d3d.device->CreateUnorderedAccessView(ps.blendSum[1], nullptr, &uavDesc, handle);

                const size_t numProbes = static_cast<size_t>(volumeDesc.probeCounts.x) * volumeDesc.probeCounts.y * volumeDesc.probeCounts.z;
                ps.generation.assign(numProbes, 0);
                ps.cached.assign(numProbes, 0);
                ps.pending.assign(numProbes, 0);
                ps.mode.assign(numProbes, PROBE_SKIP);
                ps.lastUpdate.assign(numProbes, 0);
                ps.rpfTraces.assign(numProbes, 0);
                ps.rpfSlice.assign(numProbes, 0);
                ps.rpfCycle.assign(numProbes, 0);
                ps.queue.clear();
                ps.started = false;
            #ifdef GFX_NAME_OBJECTS
                ps.schedule->SetName((L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Schedule").c_str());
                ps.hitCache[0]->SetName((L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Ray Hit Cache 0").c_str());
                ps.hitCache[1]->SetName((L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Ray Hit Cache 1").c_str());
            #endif
                return true;
            }

            void DestroyProbeSchedule(Resources& resources, size_t volumeIndex)
            {
                if (volumeIndex >= resources.probeSchedules.size()) return;
                Resources::ProbeSchedule& ps = resources.probeSchedules[volumeIndex];
                if (ps.upload) ps.upload->Unmap(0, nullptr);
                SAFE_RELEASE(ps.upload);
                SAFE_RELEASE(ps.schedule);
                SAFE_RELEASE(ps.hitCache[0]);
                SAFE_RELEASE(ps.hitCache[1]);
                SAFE_RELEASE(ps.blendPrev);
                SAFE_RELEASE(ps.blendSum[0]);
                SAFE_RELEASE(ps.blendSum[1]);
                ps = Resources::ProbeSchedule();
            }

            // RTXGI_GATHER_SPARSE (IndirectCS.hlsl): the screen's indirect light gathered at every second pixel, filled in
            // by matching surfaces (0: every pixel)
            static bool GatherSparse()
            {
                static const bool on = !getenv("RTXGI_GATHER_SPARSE") || atoi(getenv("RTXGI_GATHER_SPARSE")) != 0;
                return on;
            }

            // RTXGI_GATHER_BLOCK (IndirectCS.hlsl, default on; 0: off): the indirect light gathered once a 4 x 4 block (its nearest or farthest
            // surface, by checkerboard) and upscaled by matching surfaces; over RTXGI_GATHER_SPARSE
            // RTXGI_SW_LINES=1: the probes' rays traced a line of probes at a time (ProbeTraceRGS.hlsl's ProbeLineGen), along the
            // grid's lattice; RTXGI_LATTICE=1: the lattice's rays, traced a probe's ray at a time (both: 256 rays, even spacing)
            static bool SWLines()
            {
                const bool on = Graphics::DDGI::ProbeRayMode() == 3;
                return on;
            }
            // RTXGI_SW_SEGMENTS=1: rays per frame on the lattice, traced a segment (to the next probe on the line) a thread, then
            // each ray's result from the segments ahead (ProbeTraceRGS.hlsl's ProbeSegmentTrace, ProbeSegmentResolve)
            static bool SWSegments()
            {
                const bool on = Graphics::DDGI::ProbeRayMode() == 2;
                return on;
            }
            static bool LatticeRays()
            {
                const bool on = Graphics::DDGI::ProbeRayMode() != 0;
                return on;
            }

            // RTXGI_BLEND_FULL=1: rays per frame blended as the original, every ray into every texel (ProbeBlendingCS.hlsl's
            // RTXGI_DDGI_BLEND_INCREMENTAL off); else a probe's texels keep their sums over its rays, and only its traced rays'
            // changes are added
            static bool BlendIncremental()
            {
                static const bool on = !getenv("RTXGI_BLEND_FULL") || atoi(getenv("RTXGI_BLEND_FULL")) == 0;
                return on;
            }

            // (config.ddgi.gatherBlock, the UI's Min/Max Depth Upscale; RTXGI_GATHER_BLOCK at launch)
            static bool g_gatherBlock = true;
            static uint32_t g_gatherBlockSize = 4;  // (2, 4 or 8)
            static uint32_t GatherBlockSize(const Configs::Config& config)
            {
                const uint32_t s = config.ddgi.gatherBlockSize;
                return s <= 2u ? 2u : (s >= 8u ? 8u : 4u);
            }
            static bool GatherBlock()
            {
                return g_gatherBlock;
            }

            // A probe's index (as the shaders' DDGIGetProbeIndex, Y-up: x, then z, then y planes) from its coordinates
            static inline uint32_t ScheduleProbeIndex(int x, int y, int z, const rtxgi::int3& counts)
            {
                return static_cast<uint32_t>(x + counts.x * (z + counts.z * y));
            }

            /**
             * Chooses this frame's probes, for every volume: a budget of probes by priority (Assassin's Creed: Valhalla's
             * probe selection). 1) New probes (those a scroll brought in, then any never traced), all of them, over the
             * budget if need be; 2) of what is left, traceShare traced in turn, round robin over all probes from the biggest
             * (coarsest) cascade; 3) the rest lit again from their cached hits, round robin the same way. A traced probe's
             * rays turn (its generation), and a probe's hysteresis follows the frames since its last update.
             * The probes are counted in storage order (the scrolled index), as the shaders find them.
             */
            void ScheduleProbes(Globals& d3d, Resources& resources, const Configs::Config& config)
            {
                const UINT numVolumes = static_cast<UINT>(resources.volumes.size());
                const uint64_t frame = d3d.frameCounter; // (frameNumber restarts when the camera moves)

                // The volumes, biggest first (cascades are finest first)
                std::vector<UINT> order(numVolumes);
                for (UINT i = 0; i < numVolumes; i++) order[i] = numVolumes - 1 - i;

                uint64_t totalProbes = 0;
                for (UINT v = 0; v < numVolumes; v++)
                {
                    Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                    std::fill(ps.mode.begin(), ps.mode.end(), static_cast<uint8_t>(PROBE_SKIP));
                    ps.history.assign(ps.mode.size(), -1.f);
                    totalProbes += ps.mode.size();
                }

                // A new probe is traced a few times before it joins the round robin: relocation moves it a step a trace,
                // and its first irradiance has no history
                const uint8_t newTraces = static_cast<uint8_t>(std::clamp<uint32_t>(config.ddgi.acNewTraces, 1u, 16u));

                // Never traced probes wait in the queue (every probe, when the schedule starts)
                for (UINT oi = 0; oi < numVolumes; oi++)
                {
                    Resources::ProbeSchedule& ps = resources.probeSchedules[order[oi]];
                    if (ps.started) continue;
                    ps.started = true;
                    ps.queue.clear();
                    for (uint32_t p = 0; p < ps.mode.size(); p++) { ps.cached[p] = 0; ps.pending[p] = newTraces; ps.queue.push_back(p); ps.lastUpdate[p] = frame; }
                    DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[order[oi]]);
                    ps.startOrigin = volume->GetOrigin();
                    ps.gridBase = { 0, 0, 0 };
                }

                const UINT budget = std::max(1u, config.ddgi.acProbeBudget);
                UINT counts[3] = {};

                // ddgi.ac.raysPerFrame: every probe every frame, a slice of its fixed rays traced (the trace's probe list
                // picks the slice), the rest kept from earlier frames; a new probe traced in full once
                const bool rpf = config.ddgi.acRaysPerFrame > 0;
                resources.acRpfFrame = frame;
                // (ddgi.ac.rayBudget: the frame's rays. A probe's slice is k rays, k the largest power of two that lets every
                // probe trace one a frame; new probes, finest cascade first, all their rays first, as many as the budget
                // takes (the rest wait, still new); then the probes in turn, a slice each, as far as the budget goes. A
                // probe's slices go in its own order (rpfTraces), so one that waits a frame takes up where it was.)
                if (rpf && config.ddgi.acRayBudget > 0)
                {
                    const uint32_t numRays = static_cast<uint32_t>(static_cast<DDGIVolume*>(resources.volumes[0])->GetDesc().probeNumRays);
                    uint32_t k = 1;
                    while (k * 2u <= numRays && static_cast<uint64_t>(k) * 2u * totalProbes <= config.ddgi.acRayBudget) k *= 2u;
                    const uint32_t stride = (std::max)(numRays / k, 1u);
                    // (a new k: the probes' slices are others, their rays' turns too: every probe new)
                    if (k != resources.acRpfK)
                    {
                        for (UINT v = 0; v < numVolumes; v++) std::fill(resources.probeSchedules[v].cached.begin(), resources.probeSchedules[v].cached.end(), static_cast<uint8_t>(0));
                        resources.acRpfK = k;
                    }
                    uint64_t left = config.ddgi.acRayBudget;
                    for (UINT v = 0; v < numVolumes; v++)
                    {
                        Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                        ps.queue.clear();
                        for (uint32_t p = 0; p < ps.mode.size(); p++)
                        {
                            const bool fresh = ps.pending[p] > 0 || !ps.cached[p];
                            if (!fresh) continue;
                            // (at least one a frame, whatever the budget)
                            if (left < numRays && counts[0] > 0) continue;
                            left = left > numRays ? left - numRays : 0u;
                            ps.mode[p] = PROBE_NEW;
                            ps.history[p] = 0.f;
                            ps.pending[p] = 0;
                            const uint32_t cycle = ps.rpfTraces[p] / stride + 1u;
                            ps.rpfSlice[p] = stride - 1u;
                            ps.rpfCycle[p] = cycle;
                            ps.rpfTraces[p] = (cycle + 1u) * stride;
                            counts[0]++;
                        }
                    }
                    const uint64_t quota = left / k;
                    for (uint64_t visited = 0; visited < totalProbes && counts[1] < quota; visited++)
                    {
                        uint64_t c = resources.acRpfCursor++ % totalProbes;
                        UINT v = 0;
                        while (c >= resources.probeSchedules[v].mode.size()) { c -= resources.probeSchedules[v].mode.size(); v++; }
                        Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                        const uint32_t p = static_cast<uint32_t>(c);
                        if (ps.mode[p] != PROBE_SKIP || ps.pending[p] > 0 || !ps.cached[p]) continue;
                        ps.mode[p] = PROBE_TRACE;
                        ps.history[p] = -1.f;
                        ps.rpfSlice[p] = ps.rpfTraces[p] % stride;
                        ps.rpfCycle[p] = ps.rpfTraces[p] / stride;
                        ps.rpfTraces[p]++;
                        counts[1]++;
                    }
                    // (all traced: the cursor where it was, the round robin's order kept)
                    if (counts[1] >= totalProbes - counts[0]) resources.acRpfCursor -= totalProbes;
                }
                else if (rpf)
                {
                    resources.acRpfK = (std::min)(config.ddgi.acRaysPerFrame, 256u);
                    const uint32_t stride = (std::max)(256u / (std::max)(resources.acRpfK, 1u), 1u);
                    for (UINT v = 0; v < numVolumes; v++)
                    {
                        Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                        for (uint32_t p = 0; p < ps.mode.size(); p++)
                        {
                            const bool fresh = ps.pending[p] > 0 || !ps.cached[p];
                            // (full blend: a probe blended every rpfBlendEvery frames, in turn; traced every frame)
                            const uint32_t every = (std::max)(config.ddgi.acRpfBlendEvery, 1u);
                            // (rpfBlendThreshold: trace only, the trace marks it blended when a ray changed: ProbeTraceRGS.hlsl's RayGen)
                            const bool changeDriven = config.ddgi.acRpfBlendThreshold > 0.f && !BlendIncremental();  // (incremental: every probe blends every frame)
                            ps.mode[p] = fresh ? PROBE_NEW : ((!changeDriven && ((p + frame) % every) == 0) ? PROBE_TRACE : PROBE_TRACE_ONLY);
                            ps.history[p] = fresh ? 0.f : -1.f;  // (unused by the blend: the volume's hysteresis, as the original)
                            ps.pending[p] = 0;
                            counts[fresh ? 0 : 1]++;
                            // (every probe every frame: its slice the frame's, a new one every slice)
                            ps.rpfSlice[p] = static_cast<uint32_t>(frame % stride);
                            ps.rpfCycle[p] = static_cast<uint32_t>(frame / stride);
                        }
                        ps.queue.clear();
                    }
                }

                // 1) New probes: every one, whatever the budget (fresh probes are rebuilt in full). Each is visited once a
                // frame: those with traces left go to the back of the queue, for the next frame.
                for (UINT oi = 0; !rpf && oi < numVolumes; oi++)
                {
                    Resources::ProbeSchedule& ps = resources.probeSchedules[order[oi]];
                    for (size_t n = ps.queue.size(); n > 0; n--)
                    {
                        const uint32_t p = ps.queue.front();
                        ps.queue.pop_front();
                        if (!ps.pending[p] || ps.mode[p] != PROBE_SKIP) continue;
                        ps.mode[p] = PROBE_NEW;
                        counts[0]++;
                        // Its new traces average evenly (history 0, 1/2, 2/3, ...): they come a frame or so apart,
                        // where the volume's hysteresis would leave the first, noisy one in place
                        const float j = static_cast<float>(newTraces - ps.pending[p] + 1);
                        ps.history[p] = (j - 1.f) / j;
                        if (--ps.pending[p] > 0) ps.queue.push_back(p);
                    }
                }

                const UINT rest = budget > counts[0] ? budget - counts[0] : 0;
                const UINT traceBudget = static_cast<UINT>(rest * std::clamp(config.ddgi.acTraceShare, 0.f, 1.f) + 0.5f);

                // 1b) The probes within a probe spacing of a moving object, traced every frame: relocation moves them out
                // of its way (it only works from traced rays; a relit probe's cached hits do not have the object where it
                // is now), and their light follows it. Finest cascade first, up to the trace share (the moving objects
                // served in turn when it runs out); the round robin below keeps at least a quarter of the share.
                UINT dynamicCount = 0;
                const std::vector<rtxgi::AABB>& moving = config.ddgi.movingBounds;
                if (!rpf && config.ddgi.acDynamic && !moving.empty())
                {
                    const auto axis = [](const rtxgi::float3& f, int a) { return a == 0 ? f.x : (a == 1 ? f.y : f.z); };
                    const auto axisi = [](const rtxgi::int3& i, int a) { return a == 0 ? i.x : (a == 1 ? i.y : i.z); };
                    for (UINT v = 0; v < numVolumes && dynamicCount < traceBudget; v++)
                    {
                        Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                        DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[v]);
                        const DDGIVolumeDesc desc = volume->GetDesc();
                        const bool scrolling = desc.movementType != EDDGIVolumeMovementType::Default;
                        if (!scrolling && (desc.eulerAngles.x != 0.f || desc.eulerAngles.y != 0.f || desc.eulerAngles.z != 0.f)) continue; // (a turned grid: not handled)
                        const rtxgi::float3 origin = volume->GetOrigin();  // with the scroll (DDGIGetProbeWorldPosition)
                        const rtxgi::int3 pc = volume->GetProbeCounts();
                        const rtxgi::int3 offsets = scrolling ? volume->GetScrollOffsets() : rtxgi::int3{ 0, 0, 0 };
                        for (size_t k = 0; k < moving.size() && dynamicCount < traceBudget; k++)
                        {
                            const rtxgi::AABB& box = moving[(k + resources.acDynamicCursor) % moving.size()];
                            // The margin: three probe spacings where the object is big enough to matter to the cascade's
                            // light (at least a quarter of its spacing); in a coarser cascade only the probes it could
                            // swallow or touch (within half its size), so that cascade's passes stay idle most frames.
                            // (Three, not one: an emissive object lights the probes around it, and with one spacing those
                            // just outside caught up on its light only on their round robin turn, a step every cycle.)
                            const float size = std::max({ box.max.x - box.min.x, box.max.y - box.min.y, box.max.z - box.min.z });
                            const float maxSpacing = std::max({ desc.probeSpacing.x, desc.probeSpacing.y, desc.probeSpacing.z });
                            const bool close = 4.f * size >= maxSpacing;
                            int lo[3], hi[3];
                            bool empty = false;
                            for (int a = 0; a < 3; a++)
                            {
                                // Grid coordinate c is at origin + (c - (n - 1) / 2) * spacing
                                const float s = axis(desc.probeSpacing, a), n = static_cast<float>(axisi(pc, a));
                                const float shift = 0.5f * s * (n - 1.f) - axis(origin, a);
                                static const float dynMargin = getenv("RTXGI_AC_DYN_MARGIN") ? static_cast<float>(atof(getenv("RTXGI_AC_DYN_MARGIN"))) : 3.f;
                                const float margin = close ? s * dynMargin : 0.5f * size;
                                lo[a] = std::max(0, static_cast<int>(std::ceil((axis(box.min, a) - margin + shift) / s)));
                                hi[a] = std::min(axisi(pc, a) - 1, static_cast<int>(std::floor((axis(box.max, a) + margin + shift) / s)));
                                empty |= lo[a] > hi[a];
                            }
                            if (empty) continue;
                            for (int y = lo[1]; y <= hi[1] && dynamicCount < traceBudget; y++)
                            for (int z = lo[2]; z <= hi[2] && dynamicCount < traceBudget; z++)
                            for (int x = lo[0]; x <= hi[0] && dynamicCount < traceBudget; x++)
                            {
                                const int sx = ((x + offsets.x) % pc.x + pc.x) % pc.x;
                                const int sy = ((y + offsets.y) % pc.y + pc.y) % pc.y;
                                const int sz = ((z + offsets.z) % pc.z + pc.z) % pc.z;
                                const uint32_t p = ScheduleProbeIndex(sx, sy, sz, pc);
                                if (ps.mode[p] != PROBE_SKIP) continue;
                                ps.mode[p] = PROBE_TRACE;
                                if (ps.pending[p]) ps.pending[p]--;
                                dynamicCount++;
                            }
                        }
                    }
                    resources.acDynamicCursor++;
                }
                counts[1] = dynamicCount;
                resources.acDynamic = dynamicCount;

                // 2) Traced (the probes' hits as they are now), round robin; 3) lit again, round robin
                const UINT roundRobinTraces = std::max(traceBudget > dynamicCount ? traceBudget - dynamicCount : 0u, (traceBudget + 3u) / 4u);
                // The round robin visits the probes interleaved (a stride coprime with their count): in storage order a
                // frame's probes are neighbours, and a region of them catching up at once on light that moves (an emissive
                // moving object's) is a step on the screen every cycle; scattered, it is many small steps nobody sees
                uint64_t stride = 7919u;
                const auto gcd = [](uint64_t a, uint64_t b) { while (b) { const uint64_t t = a % b; a = b; b = t; } return a; };
                while (totalProbes > 1 && gcd(stride, totalProbes) != 1) stride += 2;
                for (int pass = 0; !rpf && pass < 2; pass++)
                {
                    const UINT passBudget = pass == 0 ? dynamicCount + roundRobinTraces : (rest > counts[1] ? rest - counts[1] : 0u);
                    uint64_t& cursor = pass == 0 ? resources.acTraceCursor : resources.acRelightCursor;
                    UINT& count = counts[1 + pass];
                    for (uint64_t visited = 0; visited < totalProbes && count < passBudget; visited++)
                    {
                        // The cursor's probe, counting the volumes biggest first
                        uint64_t c = ((cursor++ % totalProbes) * stride) % totalProbes;
                        UINT oi = 0;
                        while (c >= resources.probeSchedules[order[oi]].mode.size()) { c -= resources.probeSchedules[order[oi]].mode.size(); oi++; }
                        Resources::ProbeSchedule& ps = resources.probeSchedules[order[oi]];
                        const uint32_t p = static_cast<uint32_t>(c);
                        // (a probe with no hits cached can only be traced: it leaves the new probes' queue)
                        if (ps.mode[p] != PROBE_SKIP || (pass == 1 && !ps.cached[p])) continue;
                        ps.mode[p] = pass == 0 ? PROBE_TRACE : PROBE_RELIGHT;
                        if (ps.pending[p]) ps.pending[p]--;  // one of its new traces (its queue entry stays)
                        count++;
                    }
                }

                // A traced probe's rays turn; the schedule's texels for the GPU
                for (UINT v = 0; v < numVolumes; v++)
                {
                    Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                    DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[v]);
                    const rtxgi::int3 pc = volume->GetProbeCounts();
                    UINT8* slot = ps.uploadPtr + ps.uploadSlotBytes * d3d.frameIndex;
                    const uint32_t rpfRays = static_cast<uint32_t>(volume->GetDesc().probeNumRays);
                    const uint32_t rpfK = rpf ? (std::min)(resources.acRpfK, rpfRays) : 1u;
                    const uint32_t rpfStride = (std::max)(rpfRays / rpfK, 1u);
                    for (uint32_t p = 0; p < ps.mode.size(); p++)
                    {
                        const uint8_t mode = ps.mode[p];
                        float frames = 0.f;
                        if (mode != PROBE_SKIP)
                        {
                            if (mode == PROBE_TRACE || mode == PROBE_NEW) { ps.generation[p]++; ps.cached[p] = 1; }
                            frames = static_cast<float>(std::min<uint64_t>(frame - ps.lastUpdate[p], 1024));
                            ps.lastUpdate[p] = frame;
                        }
                        // The probe's texel (DDGIGetProbeTexelCoords, Y-up): x, z in the slice, y the slice
                        const UINT x = p % pc.x, z = (p / pc.x) % pc.z, y = p / (pc.x * pc.z);
                        const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = ps.footprints[y];
                        uint32_t* texel = reinterpret_cast<uint32_t*>(slot + fp.Offset + z * fp.Footprint.RowPitch + x * 16);
                        texel[0] = mode;
                        texel[1] = ps.generation[p];
                        memcpy(&texel[2], &frames, 4);
                        memcpy(&texel[3], &ps.history[p], 4);
                        if (rpf)
                        {
                            texel[1] = 0xFFFFFFFFu;  // (the trace: the probe's fixed rays, no rotation)
                            // (the incremental blend: w 1, the probe's texels summed over all its rays again: a new probe, and
                            // each probe once every 512 frames, in turn, against the running sums' rounding)
                            float full = (mode == PROBE_NEW || ((p + frame) % 512u) == 0u) ? 1.f : 0.f;
                            // (and z, bit 31: the rays traced this frame, k in bits 0-8, the stride 9-17, the slice 18-26: ray
                            // j * stride + slice; bit 27, lines: k lines l = j * stride + slice, rays l and l + 128)
                            if (rpfK && rpfK < rpfRays)
                            {
                                const bool lines = SWLines() && rpfRays == 256u;
                                const uint32_t k = lines ? (std::max)(rpfK / 2u, 1u) : rpfK;
                                const uint32_t stride = lines ? (std::max)(128u / k, 1u) : rpfStride;
                                const uint32_t slice = lines ? static_cast<uint32_t>(frame % stride) : ps.rpfSlice[p];
                                texel[2] = 0x80000000u | (lines ? 0x08000000u : 0u) | k | (stride << 9) | (slice << 18);
                                // (bit 28: the volume scrolled in the last two cycles: its inactive probes trace their slice too,
                                // ProbeTraceRGS.hlsl; still, they keep only their fixed rays)
                                if (ps.lastScroll != ~0ull && frame - ps.lastScroll < 2ull * stride) texel[2] |= 0x10000000u;
                                // (w, above its first bit: the frame's cycle, frame / stride: each ray turned again at its trace,
                                // ProbeRayCommon.hlsl's DDGIGetCycleRayRotation; exact in a float to 2^24)
                                full += 2.f * static_cast<float>((lines ? static_cast<uint32_t>(frame / stride) : ps.rpfCycle[p]) & 0x3FFFFFu);
                            }
                            memcpy(&texel[3], &full, 4);
                        }
                    }
                    ps.copy = true;
                }

                // Probes a scroll brings in wait for the next frame (this frame's blending clears them)
                for (UINT v = 0; v < numVolumes; v++)
                {
                    Resources::ProbeSchedule& ps = resources.probeSchedules[v];
                    DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[v]);
                    // Grid coordinate 0's place in cells (from the (effective) origin, which the SDK keeps as it folds the
                    // offsets back to 0)
                    const rtxgi::float3 origin = volume->GetOrigin();
                    const rtxgi::float3 spacing = volume->GetDesc().probeSpacing;
                    const rtxgi::int3 base = { static_cast<int>(std::floor((origin.x - ps.startOrigin.x) / spacing.x + 0.5f)),
                                               static_cast<int>(std::floor((origin.y - ps.startOrigin.y) / spacing.y + 0.5f)),
                                               static_cast<int>(std::floor((origin.z - ps.startOrigin.z) / spacing.z + 0.5f)) };
                    if (base.x == ps.gridBase.x && base.y == ps.gridBase.y && base.z == ps.gridBase.z) continue;
                    const rtxgi::int3 offsets = volume->GetScrollOffsets();
                    const rtxgi::int3 pc = volume->GetProbeCounts();
                    const rtxgi::int3 old = ps.gridBase;
                    ps.gridBase = base;
                    ps.lastScroll = frame;
                    for (int y = 0; y < pc.y; y++)
                    for (int z = 0; z < pc.z; z++)
                    for (int x = 0; x < pc.x; x++)
                    {
                        // New if its place was not in the grid before
                        const int ax = x + base.x, ay = y + base.y, az = z + base.z;
                        const bool inside = ax >= old.x && ax < old.x + pc.x && ay >= old.y && ay < old.y + pc.y && az >= old.z && az < old.z + pc.z;
                        if (inside) continue;
                        const int sx = ((x + offsets.x) % pc.x + pc.x) % pc.x;
                        const int sy = ((y + offsets.y) % pc.y + pc.y) % pc.y;
                        const int sz = ((z + offsets.z) % pc.z + pc.z) % pc.z;
                        const uint32_t p = ScheduleProbeIndex(sx, sy, sz, pc);
                        ps.cached[p] = 0;
                        if (!ps.pending[p]) ps.queue.push_back(p);
                        ps.pending[p] = newTraces;
                        ps.lastUpdate[p] = frame;
                    }
                }

                memcpy(resources.acCounts, counts, sizeof(counts));
                resources.acNewWindow += counts[0];
            }

            /**
             * Copies this frame's probe schedules to the GPU (before the probe rays).
             */
            void CopyProbeSchedules(Globals& d3d, Resources& resources)
            {
                std::vector<D3D12_RESOURCE_BARRIER> barriers;
                for (Resources::ProbeSchedule& ps : resources.probeSchedules)
                {
                    if (!ps.copy || !ps.schedule) continue;
                    D3D12_RESOURCE_BARRIER barrier = {};
                    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    barrier.Transition.pResource = ps.schedule;
                    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                    barriers.push_back(barrier);
                }
                if (barriers.empty()) return;
                d3d.cmdList[d3d.frameIndex]->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
                for (Resources::ProbeSchedule& ps : resources.probeSchedules)
                {
                    if (!ps.copy || !ps.schedule) continue;
                    for (UINT s = 0; s < ps.slices; s++)
                    {
                        D3D12_TEXTURE_COPY_LOCATION dst = {};
                        dst.pResource = ps.schedule;
                        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                        dst.SubresourceIndex = s;
                        D3D12_TEXTURE_COPY_LOCATION src = {};
                        src.pResource = ps.upload;
                        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                        src.PlacedFootprint = ps.footprints[s];
                        src.PlacedFootprint.Offset += ps.uploadSlotBytes * d3d.frameIndex;
                        d3d.cmdList[d3d.frameIndex]->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                    }
                }
                for (D3D12_RESOURCE_BARRIER& b : barriers) std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
                d3d.cmdList[d3d.frameIndex]->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
                for (Resources::ProbeSchedule& ps : resources.probeSchedules) ps.copy = false;
            }

        #if !RTXGI_DDGI_RESOURCE_MANAGEMENT
            /**
             * Create the resources used by a DDGIVolume.
             */
            bool CreateDDGIVolumeResources(
                Globals& d3d,
                GlobalResources& d3dResources,
                Resources& resources,
                const DDGIVolumeDesc& volumeDesc,
                DDGIVolumeResources& volumeResources,
                std::vector<Shaders::ShaderProgram>& shaders,
                std::ofstream& log)
            {
                log << "\tCreating resources for DDGIVolume: \"" << volumeDesc.name << "\"...";
                std::flush(log);

                UINT arraySize = 0;
                UINT variabilityAverageArraySize = 0;

                // Create the texture arrays
                {
                    UINT width = 0;
                    UINT height = 0;
                    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;

                    // Probe ray data texture
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::RayData, width, height, arraySize);
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::RayData, volumeDesc.probeRayDataFormat);

                        TextureDesc desc = { width, height, arraySize, 1, format, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeRayData), "create DDGIVolume ray data texture array!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Ray Data";
                        volumeResources.unmanaged.probeRayData->SetName(name.c_str());
                    #endif
                    }

                    // Probe irradiance texture
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Irradiance, width, height, arraySize);
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Irradiance, volumeDesc.probeIrradianceFormat);

                        TextureDesc desc = { width, height, arraySize, 1, format, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeIrradiance), "create DDGIVolume probe irradiance texture array!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Irradiance";
                        volumeResources.unmanaged.probeIrradiance->SetName(name.c_str());
                    #endif
                    }

                    // Probe distance texture
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Distance, width, height, arraySize);
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Distance, volumeDesc.probeDistanceFormat);

                        TextureDesc desc = { width, height, arraySize, 1, format, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeDistance), "create DDGIVolume probe distance texture array!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Distance";
                        volumeResources.unmanaged.probeDistance->SetName(name.c_str());
                    #endif
                    }

                    // Probe data texture
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Data, width, height, arraySize);
                        if (width <= 0 || height <= 0) return false;
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Data, volumeDesc.probeDataFormat);

                        TextureDesc desc = { width, height, arraySize, 1, format, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeData), "create DDGIVolume probe data texture array!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Data";
                        volumeResources.unmanaged.probeData->SetName(name.c_str());
                    #endif
                    }

                    // Probe variability texture
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::Variability, width, height, arraySize);
                        if (width <= 0 || height <= 0) return false;
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Variability, volumeDesc.probeVariabilityFormat);

                        TextureDesc desc = { width, height, arraySize, 1, format, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeVariability), "create DDGIVolume Probe variability texture!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Variability";
                        volumeResources.unmanaged.probeVariability->SetName(name.c_str());
                    #endif
                    }

                    // Probe variability average
                    {
                        GetDDGIVolumeTextureDimensions(volumeDesc, EDDGIVolumeTextureType::VariabilityAverage, width, height, variabilityAverageArraySize);
                        if (width <= 0 || height <= 0) return false;
                        format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::VariabilityAverage, volumeDesc.probeVariabilityFormat);

                        TextureDesc desc = { width, height, variabilityAverageArraySize, 1, format, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        CHECK(CreateTexture(d3d, desc, &volumeResources.unmanaged.probeVariabilityAverage), "create DDGIVolume Probe variability average texture!", log);
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Variability Average";
                        volumeResources.unmanaged.probeVariabilityAverage->SetName(name.c_str());
                    #endif
                        BufferDesc readbackDesc = { sizeof(float)*2, 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                        CHECK(CreateBuffer(d3d, readbackDesc, &volumeResources.unmanaged.probeVariabilityReadback), "create DDGIVolume Probe variability readback buffer!", log);
                    #ifdef GFX_NAME_OBJECTS
                        name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Variability Readback";
                        volumeResources.unmanaged.probeVariabilityReadback->SetName(name.c_str());
                    #endif
                    }
                }

                // Create the resource descriptors
                {
                    D3D12_CPU_DESCRIPTOR_HANDLE srvHandle, uavHandle;
                    D3D12_CPU_DESCRIPTOR_HANDLE heapStart = rtxgi::HeapStartCPU(volumeResources.descriptorHeap.resources);
                    D3D12_CPU_DESCRIPTOR_HANDLE rtvHeapStart = rtxgi::HeapStartCPU(resources.rtvDescriptorHeap);

                    UINT rtvDescSize = d3d.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);

                    // Describe resource views (RTVs are used for clearing the texture arrays)
                    D3D12_RENDER_TARGET_VIEW_DESC rtvDesc = {};
                    rtvDesc.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                    rtvDesc.Texture2DArray.ArraySize = arraySize;

                    D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
                    uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
                    uavDesc.Texture2DArray.ArraySize = arraySize;

                    D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                    srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    srvDesc.Texture2DArray.ArraySize = arraySize;
                    srvDesc.Texture2DArray.MipLevels = 1;
                    srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

                    // Get the volume's descriptor heap info
                    const DDGIVolumeDescriptorHeapDesc& heapDesc = volumeResources.descriptorHeap;

                    // Get the volume's resource indices (on the descriptor heap)
                    const DDGIVolumeResourceIndices& resourceIndices = heapDesc.resourceIndices;

                    // Ray Data texture descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.rayDataUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.rayDataSRVIndex * heapDesc.entrySize);

                        srvDesc.Format = uavDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::RayData, volumeDesc.probeRayDataFormat);
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeRayData, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeRayData, &srvDesc, srvHandle);
                    }

                    // Probe Irradiance texture array descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.probeIrradianceUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.probeIrradianceSRVIndex * heapDesc.entrySize);
                        volumeResources.unmanaged.probeIrradianceRTV.ptr = rtvHeapStart.ptr + (volumeDesc.index * GetDDGIVolumeNumRTVDescriptors() * rtvDescSize);

                        srvDesc.Format = uavDesc.Format = rtvDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Irradiance, volumeDesc.probeIrradianceFormat);
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeIrradiance, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeIrradiance, &srvDesc, srvHandle);
                        d3d.device->CreateRenderTargetView(volumeResources.unmanaged.probeIrradiance, &rtvDesc, volumeResources.unmanaged.probeIrradianceRTV);
                    }

                    // Probe Distance texture array descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.probeDistanceUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.probeDistanceSRVIndex * heapDesc.entrySize);
                        volumeResources.unmanaged.probeDistanceRTV.ptr = rtvHeapStart.ptr + ((volumeDesc.index * GetDDGIVolumeNumRTVDescriptors() + 1) * rtvDescSize);

                        srvDesc.Format = uavDesc.Format = rtvDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Distance, volumeDesc.probeDistanceFormat);
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeDistance, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeDistance, &srvDesc, srvHandle);
                        d3d.device->CreateRenderTargetView(volumeResources.unmanaged.probeDistance, &rtvDesc, volumeResources.unmanaged.probeDistanceRTV);
                    }

                    // Probe Data texture array descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.probeDataUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.probeDataSRVIndex * heapDesc.entrySize);

                        srvDesc.Format = uavDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Data, volumeDesc.probeDataFormat);
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeData, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeData, &srvDesc, srvHandle);
                    }

                    // Probe variability texture descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.probeVariabilityUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.probeVariabilitySRVIndex * heapDesc.entrySize);

                        srvDesc.Format = uavDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::Variability, volumeDesc.probeVariabilityFormat);
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeVariability, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeVariability, &srvDesc, srvHandle);
                    }

                    // Probe variability average texture descriptors
                    {
                        uavHandle.ptr = heapStart.ptr + (resourceIndices.probeVariabilityAverageUAVIndex * heapDesc.entrySize);
                        srvHandle.ptr = heapStart.ptr + (resourceIndices.probeVariabilityAverageSRVIndex * heapDesc.entrySize);

                        srvDesc.Format = uavDesc.Format = GetDDGIVolumeTextureFormat(EDDGIVolumeTextureType::VariabilityAverage, volumeDesc.probeVariabilityFormat);
                        srvDesc.Texture2DArray.ArraySize = uavDesc.Texture2DArray.ArraySize = variabilityAverageArraySize;
                        d3d.device->CreateUnorderedAccessView(volumeResources.unmanaged.probeVariabilityAverage, nullptr, &uavDesc, uavHandle);
                        d3d.device->CreateShaderResourceView(volumeResources.unmanaged.probeVariabilityAverage, &srvDesc, srvHandle);
                    }
                }

                // The probe schedule and ray hit cache (Assassin's Creed style probe updates, off until chosen)
                if (!CreateProbeSchedule(d3d, resources, volumeDesc, volumeResources.descriptorHeap.resources, volumeResources.descriptorHeap.entrySize, log)) return false;

                // Set or create the root signature
                {
            #if RTXGI_DDGI_BINDLESS_RESOURCES
                // Pass a pointer to the global root signature
                volumeResources.unmanaged.rootSignature = d3dResources.rootSignature;
            #else
                // Create the volume's root signature (when not using bindless and the global root signature)
                ID3DBlob* signature = nullptr;
                if (!GetDDGIVolumeRootSignatureDesc(volumeResources.descriptorHeap, signature)) return false;

                D3DCHECK(d3d.device->CreateRootSignature(0, signature->GetBufferPointer(), signature->GetBufferSize(), IID_PPV_ARGS(&volumeResources.unmanaged.rootSignature)));
                SAFE_RELEASE(signature);
                #ifdef GFX_NAME_OBJECTS
                    std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Root Signature ";
                    volumeResources.unmanaged.rootSignature->SetName(name.c_str());
                #endif
            #endif
                }

                // Create the pipeline state objects
                {
                    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
                    desc.pRootSignature = volumeResources.unmanaged.rootSignature;

                    UINT shaderIndex = 0;

                    // Probe Irradiance Blending PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeBlendingIrradiancePSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Irradiance Blending PSO";
                        volumeResources.unmanaged.probeBlendingIrradiancePSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Distance Blending PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeBlendingDistancePSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Distance Blending PSO";
                        volumeResources.unmanaged.probeBlendingDistancePSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Relocation PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeRelocation.updatePSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Relocation PSO";
                        volumeResources.unmanaged.probeRelocation.updatePSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Relocation Reset PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeRelocation.resetPSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Relocation Reset PSO";
                        volumeResources.unmanaged.probeRelocation.resetPSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Classification PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeClassification.updatePSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Classification PSO";
                        volumeResources.unmanaged.probeClassification.updatePSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Classification Reset PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeClassification.resetPSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Classification Reset PSO";
                        volumeResources.unmanaged.probeClassification.resetPSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;
                    }

                    // Probe Variability Reduction PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeVariabilityPSOs.reductionPSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Variability Reduction PSO";
                        volumeResources.unmanaged.probeVariabilityPSOs.reductionPSO->SetName(name.c_str());
                    #endif
                        shaderIndex++;

                    }

                    // Probe Variability Extra Reduction PSO
                    {
                        desc.CS.BytecodeLength = shaders[shaderIndex].bytecode->GetBufferSize();
                        desc.CS.pShaderBytecode = shaders[shaderIndex].bytecode->GetBufferPointer();
                        D3DCHECK(d3d.device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&volumeResources.unmanaged.probeVariabilityPSOs.extraReductionPSO)));
                    #ifdef GFX_NAME_OBJECTS
                        std::wstring name = L"DDGIVolume[" + std::to_wstring(volumeDesc.index) + L"], Probe Variability Extra Reduction PSO";
                        volumeResources.unmanaged.probeVariabilityPSOs.extraReductionPSO->SetName(name.c_str());
                    #endif
                    }
                }

                log << "done.";
                std::flush(log);
                return true;
            }

            /**
             * Release resources used by a DDGIVolume.
             */
            void DestroyDDGIVolumeResources(Resources& resources, size_t volumeIndex)
            {
                // Get the volume
                DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[volumeIndex]);

            #if !RTXGI_DDGI_BINDLESS_RESOURCES
                if (volume->GetRootSignature()) volume->GetRootSignature()->Release();
            #endif

                // Release textures
                if (volume->GetProbeRayData()) volume->GetProbeRayData()->Release();
                if (volume->GetProbeIrradiance()) volume->GetProbeIrradiance()->Release();
                if (volume->GetProbeDistance()) volume->GetProbeDistance()->Release();
                if (volume->GetProbeData()) volume->GetProbeData()->Release();
                if (volume->GetProbeVariability()) volume->GetProbeVariability()->Release();
                if (volume->GetProbeVariabilityAverage()) volume->GetProbeVariabilityAverage()->Release();
                if (volume->GetProbeVariabilityReadback()) volume->GetProbeVariabilityReadback()->Release();
                DestroyProbeSchedule(resources, volumeIndex);

                // Release PSOs
                if (volume->GetProbeBlendingIrradiancePSO()) volume->GetProbeBlendingIrradiancePSO()->Release();
                if (volume->GetProbeBlendingDistancePSO()) volume->GetProbeBlendingDistancePSO()->Release();
                if (volume->GetProbeRelocationPSO()) volume->GetProbeRelocationPSO()->Release();
                if (volume->GetProbeRelocationResetPSO()) volume->GetProbeRelocationResetPSO()->Release();
                if (volume->GetProbeClassificationPSO()) volume->GetProbeClassificationPSO()->Release();
                if (volume->GetProbeClassificationResetPSO()) volume->GetProbeClassificationResetPSO()->Release();
                if (volume->GetProbeVariabilityReductionPSO()) volume->GetProbeVariabilityReductionPSO()->Release();
                if (volume->GetProbeVariabilityExtraReductionPSO()) volume->GetProbeVariabilityExtraReductionPSO()->Release();

                // Clear pointers
                volume->Destroy();
            }
        #endif // !RTXGI_DDGI_RESOURCE_MANAGEMENT

            //----------------------------------------------------------------------------------------------------------
            // DDGIVolume Creation Helper Functions
            //----------------------------------------------------------------------------------------------------------

            /**
             * Populates a DDGIVolumeDesc structure from configuration data.
             */
            void GetDDGIVolumeDesc(const Configs::DDGIVolume& config, DDGIVolumeDesc& volumeDesc)
            {
                size_t size = config.name.size();
                volumeDesc.name = new char[size + 1];
                memset(volumeDesc.name, 0, size + 1);
                memcpy(volumeDesc.name, config.name.c_str(), size);

                volumeDesc.index = config.index;
                volumeDesc.rngSeed = config.rngSeed;
                volumeDesc.origin = { config.origin.x, config.origin.y, config.origin.z };
                volumeDesc.eulerAngles = { config.eulerAngles.x, config.eulerAngles.y, config.eulerAngles.z, };
                volumeDesc.probeSpacing = { config.probeSpacing.x, config.probeSpacing.y, config.probeSpacing.z };
                volumeDesc.probeCounts = { config.probeCounts.x, config.probeCounts.y, config.probeCounts.z, };
                volumeDesc.probeNumRays = config.probeNumRays;
                volumeDesc.probeNumIrradianceTexels = config.probeNumIrradianceTexels;
                volumeDesc.probeNumIrradianceInteriorTexels = (config.probeNumIrradianceTexels - 2);
                volumeDesc.probeNumDistanceTexels = config.probeNumDistanceTexels;
                volumeDesc.probeNumDistanceInteriorTexels = (config.probeNumDistanceTexels - 2);
                volumeDesc.probeHysteresis = config.probeHysteresis;
                volumeDesc.probeNormalBias = config.probeNormalBias;
                volumeDesc.probeViewBias = config.probeViewBias;
                volumeDesc.probeMaxRayDistance = config.probeMaxRayDistance;
                volumeDesc.probeIrradianceThreshold = config.probeIrradianceThreshold;
                volumeDesc.probeBrightnessThreshold = config.probeBrightnessThreshold;

                volumeDesc.showProbes = config.showProbes;
                volumeDesc.probeVisType = config.probeVisType;

                volumeDesc.probeRayDataFormat = config.textureFormats.rayDataFormat;
                volumeDesc.probeIrradianceFormat = config.textureFormats.irradianceFormat;
                volumeDesc.probeDistanceFormat = config.textureFormats.distanceFormat;
                volumeDesc.probeDataFormat = config.textureFormats.dataFormat;
                volumeDesc.probeVariabilityFormat = config.textureFormats.variabilityFormat;

                volumeDesc.probeRelocationEnabled = config.probeRelocationEnabled;
                volumeDesc.probeMinFrontfaceDistance = config.probeMinFrontfaceDistance;
                volumeDesc.probeClassificationEnabled = config.probeClassificationEnabled;
                volumeDesc.probeVariabilityEnabled = config.probeVariabilityEnabled;

                if (config.infiniteScrollingEnabled) volumeDesc.movementType = EDDGIVolumeMovementType::Scrolling;
                else volumeDesc.movementType = EDDGIVolumeMovementType::Default;
            }

            /**
             * Populates a DDGIVolumeResource structure.
             * In unmanaged resource mode, the application creates DDGIVolume graphics resources in CreateDDGIVolumeResources().
             * In managed resource mode, the RTXGI SDK creates DDGIVolume graphics resources.
             */
            bool GetDDGIVolumeResources(
                Globals& d3d,
                GlobalResources& d3dResources,
                Resources& resources,
                const DDGIVolumeDesc& volumeDesc,
                DDGIVolumeResources& volumeResources,
                std::vector<Shaders::ShaderProgram>& volumeShaders,
                std::ofstream& log)
            {
                std::string msg;

                // Load and compile the volume's shaders
                msg = "failed to compile shaders for DDGIVolume[" + std::to_string(volumeDesc.index) + "] (\"" + volumeDesc.name + "\")!\n";
                CHECK(Graphics::DDGI::CompileDDGIVolumeShaders(d3d, volumeDesc, volumeShaders, false, log), msg.c_str(), log);

                // Set the descriptor heap pointer and entry size
                DDGIVolumeDescriptorHeapDesc& descHeap = volumeResources.descriptorHeap;
                descHeap.resources = d3dResources.srvDescHeap;
            #if RTXGI_DDGI_BINDLESS_RESOURCES
                descHeap.samplers = d3dResources.samplerDescHeap;
            #endif
                descHeap.entrySize = d3dResources.srvDescHeapEntrySize;

                // Set the volume's resource indices on the descriptor heap
                descHeap.constantsIndex = DescriptorHeapOffsets::STB_DDGI_VOLUME_CONSTS;
                descHeap.resourceIndicesIndex = DescriptorHeapOffsets::STB_DDGI_VOLUME_RESOURCE_INDICES;
                descHeap.resourceIndices.rayDataUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors());
                descHeap.resourceIndices.rayDataSRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors());
                descHeap.resourceIndices.probeIrradianceUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 1;
                descHeap.resourceIndices.probeIrradianceSRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 1;
                descHeap.resourceIndices.probeDistanceUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 2;
                descHeap.resourceIndices.probeDistanceSRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 2;
                descHeap.resourceIndices.probeDataUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 3;
                descHeap.resourceIndices.probeDataSRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 3;
                descHeap.resourceIndices.probeVariabilityUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 4;
                descHeap.resourceIndices.probeVariabilitySRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 4;
                descHeap.resourceIndices.probeVariabilityAverageUAVIndex = DescriptorHeapOffsets::UAV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 5;
                descHeap.resourceIndices.probeVariabilityAverageSRVIndex = DescriptorHeapOffsets::SRV_DDGI_VOLUME_TEX2DARRAY + (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 5;
                descHeap.resourceIndices.probeScheduleUAVIndex = 0xFFFFFFFF;  // per-probe scheduling off (see Update())
                descHeap.resourceIndices.probeScheduleSRVIndex = 0xFFFFFFFF;
                descHeap.resourceIndices.rayHitCacheUAVIndex = 0xFFFFFFFF;
                descHeap.resourceIndices.rayHitCacheSRVIndex = 0xFFFFFFFF;

                // Set the volume constants structured buffer pointers and size
                volumeResources.constantsBuffer = resources.volumeConstantsSTB;
                volumeResources.constantsBufferUpload = resources.volumeConstantsSTBUpload;
                volumeResources.constantsBufferSizeInBytes = resources.volumeConstantsSTBSizeInBytes;

                // The Test Harness *always* accesses resources bindlessly when ray tracing, see RayTraceVolume().
                // We store the bindless resource indices with the DDGIVolume so we can use the UploadDDGIVolumeResourceIndices() helper
                // function to transfer the bindless indices to the GPU. SDK shaders ignore these values when not in bindless mode.
            #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
                volumeResources.bindless.type = EBindlessType::RESOURCE_ARRAYS;
            #elif RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP
                volumeResources.bindless.type = EBindlessType::DESCRIPTOR_HEAP;
            #endif

                // Regardless of what the host application chooses for resource binding, all SDK shaders can operate in either bound or bindless modes
                volumeResources.bindless.enabled = (bool)RTXGI_DDGI_BINDLESS_RESOURCES;

                // Set the resource indices structured buffer pointers and size
                volumeResources.bindless.resourceIndicesBuffer = resources.volumeResourceIndicesSTB;
                volumeResources.bindless.resourceIndicesBufferUpload = resources.volumeResourceIndicesSTBUpload;
                volumeResources.bindless.resourceIndicesBufferSizeInBytes = resources.volumeResourceIndicesSTBSizeInBytes;

                // Set the resource array indices of volume resources
                DDGIVolumeResourceIndices& resourceIndices = volumeResources.bindless.resourceIndices;
                resourceIndices.rayDataUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors());
                resourceIndices.rayDataSRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors());
                resourceIndices.probeIrradianceUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 1;
                resourceIndices.probeIrradianceSRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 1;
                resourceIndices.probeDistanceUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 2;
                resourceIndices.probeDistanceSRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 2;
                resourceIndices.probeDataUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 3;
                resourceIndices.probeDataSRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 3;
                resourceIndices.probeVariabilityUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 4;
                resourceIndices.probeVariabilitySRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 4;
                resourceIndices.probeVariabilityAverageUAVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 5;
                resourceIndices.probeVariabilityAverageSRVIndex = (volumeDesc.index * rtxgi::GetDDGIVolumeNumTex2DArrayDescriptors()) + 5;
                resourceIndices.probeScheduleUAVIndex = 0xFFFFFFFF;  // per-probe scheduling off (see Update())
                resourceIndices.probeScheduleSRVIndex = 0xFFFFFFFF;
                resourceIndices.rayHitCacheUAVIndex = 0xFFFFFFFF;
                resourceIndices.rayHitCacheSRVIndex = 0xFFFFFFFF;

            #if RTXGI_DDGI_RESOURCE_MANAGEMENT
                // Enable "Managed Mode", the RTXGI SDK creates graphics objects
                volumeResources.managed.enabled = true;

                // Pass the D3D device to use for resource creation
                volumeResources.managed.device = d3d.device;

                // Pass compiled shader bytecode
                assert(volumeShaders.size() >= 2);
                volumeResources.managed.probeBlendingIrradianceCS = { volumeShaders[0].bytecode->GetBufferPointer(), volumeShaders[0].bytecode->GetBufferSize() };
                volumeResources.managed.probeBlendingDistanceCS = { volumeShaders[1].bytecode->GetBufferPointer(), volumeShaders[1].bytecode->GetBufferSize() };

                assert(volumeShaders.size() >= 4);
                volumeResources.managed.probeRelocation.updateCS = { volumeShaders[2].bytecode->GetBufferPointer(), volumeShaders[2].bytecode->GetBufferSize() };
                volumeResources.managed.probeRelocation.resetCS = { volumeShaders[3].bytecode->GetBufferPointer(), volumeShaders[3].bytecode->GetBufferSize() };

                assert(volumeShaders.size() >= 6);
                volumeResources.managed.probeClassification.updateCS = { volumeShaders[4].bytecode->GetBufferPointer(), volumeShaders[4].bytecode->GetBufferSize() };
                volumeResources.managed.probeClassification.resetCS = { volumeShaders[5].bytecode->GetBufferPointer(), volumeShaders[5].bytecode->GetBufferSize() };

                assert(volumeShaders.size() == 8);
                volumeResources.managed.probeVariability.reductionCS = { volumeShaders[6].bytecode->GetBufferPointer(), volumeShaders[6].bytecode->GetBufferSize() };
                volumeResources.managed.probeVariability.extraReductionCS = { volumeShaders[7].bytecode->GetBufferPointer(), volumeShaders[7].bytecode->GetBufferSize() };
            #else
                // Enable "Unmanaged Mode", the application creates graphics objects
                volumeResources.unmanaged.enabled = true;

                #if RTXGI_DDGI_BINDLESS_RESOURCES
                    // Root parameter slot locations in the application's root signature
                    // See Direct3D12.cpp::CreateGlobalRootSignature()
                    volumeResources.unmanaged.rootParamSlotRootConstants = 1;
                    volumeResources.unmanaged.rootParamSlotSamplerDescriptorTable = 2;
                    volumeResources.unmanaged.rootParamSlotResourceDescriptorTable = 3;
                #else
                    // Root parameter slot locations in the RTXGI DDGIVolume root signature
                    // See DDGIVolume_D3D12.cpp::GetDDGIVolumeRootSignatureDesc()
                    volumeResources.unmanaged.rootParamSlotRootConstants = 0;
                    volumeResources.unmanaged.rootParamSlotResourceDescriptorTable = 1;
                #endif

                // Create the volume's resources
                msg = "failed to create resources for DDGIVolume[" + std::to_string(volumeDesc.index) + "] (\"" + volumeDesc.name + "\")!\n";
                CHECK(CreateDDGIVolumeResources(d3d, d3dResources, resources, volumeDesc, volumeResources, volumeShaders, log), msg.c_str(), log);
            #endif

                return true;
            }

            /**
             * Create a DDGIVolume.
             */
            bool CreateDDGIVolume(
                Globals& d3d,
                GlobalResources& d3dResources,
                Resources& resources,
                const Configs::DDGIVolume& volumeConfig,
                std::ofstream& log)
            {
                // Destroy the volume if one already exists at the given index
                if (volumeConfig.index < static_cast<UINT>(resources.volumes.size()))
                {
                    if (resources.volumes[volumeConfig.index])
                    {
                    #if RTXGI_DDGI_RESOURCE_MANAGEMENT
                        resources.volumes[volumeConfig.index]->Destroy();
                    #else
                        DestroyDDGIVolumeResources(resources, volumeConfig.index);
                    #endif
                        SAFE_DELETE(resources.volumeDescs[volumeConfig.index].name);
                        SAFE_DELETE(resources.volumes[volumeConfig.index]);
                        resources.numVolumeVariabilitySamples[volumeConfig.index] = 0;
                    }
                }
                else
                {
                    resources.volumeDescs.emplace_back();
                    resources.volumes.emplace_back();
                    resources.numVolumeVariabilitySamples.emplace_back();
                }

                // Describe the DDGIVolume's properties
                DDGIVolumeDesc& volumeDesc = resources.volumeDescs[volumeConfig.index];
                GetDDGIVolumeDesc(volumeConfig, volumeDesc);

                // Describe the DDGIVolume's resources and shaders
                DDGIVolumeResources volumeResources;
                std::vector<Shaders::ShaderProgram> volumeShaders;
                GetDDGIVolumeResources(d3d, d3dResources, resources, volumeDesc, volumeResources, volumeShaders, log);

                // Create a new DDGIVolume
                DDGIVolume* volume = new DDGIVolume();
                ERTXGIStatus status = volume->Create(volumeDesc, volumeResources);
                if (status != ERTXGIStatus::OK)
                {
                    log << "\nError: failed to create the DDGIVolume!";
                    std::flush(log);
                    return false;
                }

                // Store the volume's pointer
                resources.volumes[volumeConfig.index] = volume;

                // Release the volume's shader bytecode
                for (size_t shaderIndex = 0; shaderIndex < volumeShaders.size(); shaderIndex++)
                {
                    volumeShaders[shaderIndex].Release();
                }
                volumeShaders.clear();

                return true;
            }

            /**
             * Creates the RTV descriptor heap for all DDGIVolumes.
             */
            bool CreateRTVDescriptorHeap(Globals& d3d, Resources& resources, UINT volumeCount)
            {
                // Describe the RTV heap
                D3D12_DESCRIPTOR_HEAP_DESC heapDesc = {};
                heapDesc.NumDescriptors = volumeCount * GetDDGIVolumeNumRTVDescriptors();
                heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;

                // Create the RTV heap
                HRESULT hr = d3d.device->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&resources.rtvDescriptorHeap));
                if (FAILED(hr)) return false;
            #ifdef RTXGI_GFX_NAME_OBJECTS
                resources.rtvDescriptorHeap->SetName(L"DDGI RTV Descriptor Heap");
            #endif

                return true;
            }

            /**
             * Creates the DDGIVolume resource indices structured buffer.
             */
            bool CreateDDGIVolumeResourceIndicesBuffer(Globals& d3d, GlobalResources& d3dResources, Resources& resources, UINT volumeCount, std::ofstream& log)
            {
                resources.volumeResourceIndicesSTBSizeInBytes = sizeof(DDGIVolumeResourceIndices) * volumeCount;
                if (resources.volumeResourceIndicesSTBSizeInBytes == 0) return true; // scenes with no DDGIVolumes are valid

                // Create the DDGIVolume resource indices upload buffer resource (double buffered)
                BufferDesc desc = { 2 * resources.volumeResourceIndicesSTBSizeInBytes, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.volumeResourceIndicesSTBUpload), "create DDGIVolume resource indices upload structured buffer!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.volumeResourceIndicesSTBUpload->SetName(L"DDGIVolume Resource Indices Upload Structured Buffer");
            #endif

                // Create the DDGIVolume resource indices device buffer resource
                desc = { resources.volumeResourceIndicesSTBSizeInBytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.volumeResourceIndicesSTB), "create DDGIVolume resource indices structured buffer!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.volumeResourceIndicesSTB->SetName(L"DDGIVolume Resource Indices Structured Buffer");
            #endif

                // Add the resource indices structured buffer SRV to the descriptor heap
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = DXGI_FORMAT_UNKNOWN;
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                srvDesc.Buffer.NumElements = volumeCount;
                srvDesc.Buffer.StructureByteStride = sizeof(DDGIVolumeResourceIndices);
                srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

                D3D12_CPU_DESCRIPTOR_HANDLE handle;
                handle.ptr = d3dResources.srvDescHeapStart.ptr + (DescriptorHeapOffsets::STB_DDGI_VOLUME_RESOURCE_INDICES * d3dResources.srvDescHeapEntrySize);
                d3d.device->CreateShaderResourceView(resources.volumeResourceIndicesSTB, &srvDesc, handle);

                return true;
            }

            /**
             * Creates the DDGIVolume constants structured buffer.
             */
            bool CreateDDGIVolumeConstantsBuffer(Globals& d3d, GlobalResources& d3dResources, Resources& resources, UINT volumeCount, std::ofstream& log)
            {
                resources.volumeConstantsSTBSizeInBytes = sizeof(DDGIVolumeDescGPUPacked) * volumeCount;
                if (resources.volumeConstantsSTBSizeInBytes == 0) return true; // scenes with no DDGIVolumes are valid

                // Create the DDGIVolume constants upload buffer resource (double buffered)
                BufferDesc desc = { 2 * resources.volumeConstantsSTBSizeInBytes, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.volumeConstantsSTBUpload), "create DDGIVolume constants upload structured buffer!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.volumeConstantsSTBUpload->SetName(L"DDGIVolume Constants Upload Structured Buffer");
            #endif

                // Create the DDGIVolume constants device buffer resource
                desc = { resources.volumeConstantsSTBSizeInBytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.volumeConstantsSTB), "create DDGIVolume constants structured buffer!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.volumeConstantsSTB->SetName(L"DDGIVolume Constants Structured Buffer");
            #endif

            #if !RTXGI_DDGI_RESOURCE_MANAGEMENT
                // Add the constants structured buffer SRV to the descriptor heap
                D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = DXGI_FORMAT_UNKNOWN;
                srvDesc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                srvDesc.Buffer.NumElements = volumeCount;
                srvDesc.Buffer.StructureByteStride = sizeof(DDGIVolumeDescGPUPacked);
                srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;

                D3D12_CPU_DESCRIPTOR_HANDLE handle;
                handle.ptr = d3dResources.srvDescHeapStart.ptr + (DescriptorHeapOffsets::STB_DDGI_VOLUME_CONSTS * d3dResources.srvDescHeapEntrySize);
                d3d.device->CreateShaderResourceView(resources.volumeConstantsSTB, &srvDesc, handle);
            #endif

                return true;
            }

            //----------------------------------------------------------------------------------------------------------
            // Private Functions
            //----------------------------------------------------------------------------------------------------------

            bool CreateTextures(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                SAFE_RELEASE(resources.output);

                // Create the output (R16G16B16A16_FLOAT) texture resource
                // (RTXGI_GATHER_BLOCK: the blocks' irradiance in rows below the image, IndirectCS.hlsl)
                const uint32_t outputHeight = static_cast<uint32_t>(d3d.height) + (GatherBlock() ? static_cast<uint32_t>(DivRoundUp(d3d.height, g_gatherBlockSize)) : 0u);
                TextureDesc desc = { static_cast<uint32_t>(d3d.width), outputHeight, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                CHECK(CreateTexture(d3d, desc, &resources.output), "create DDGI output texture resource!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.output->SetName(L"DDGI Output");
            #endif

                // Add the DDGIOutput texture UAV to the descriptor heap
                D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
                uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                uavDesc.Format = desc.format;

                D3D12_CPU_DESCRIPTOR_HANDLE handle;
                handle.ptr = d3dResources.srvDescHeapStart.ptr + (DescriptorHeapOffsets::UAV_DDGI_OUTPUT * d3dResources.srvDescHeapEntrySize);
                d3d.device->CreateUnorderedAccessView(resources.output, nullptr, &uavDesc, handle);

                return true;
            }

            bool LoadAndCompileShaders(Globals& d3d, Resources& resources, UINT numVolumes, std::ofstream& log)
            {
                // Release existing shaders
                resources.rtShaders.Release();
                resources.indirectCS.Release();
                resources.indirectFillCS[0].Release(); resources.indirectFillCS[1].Release();

                std::wstring root = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end());

                // Load and compile the ray generation shader
                {
                    resources.rtShaders.rgs.filepath = root + L"shaders/ddgi/ProbeTraceRGS.hlsl";
                    resources.rtShaders.rgs.entryPoint = L"RayGen";
                    resources.rtShaders.rgs.exportName = L"DDGIProbeTraceRGS";
                    Shaders::AddDefine(resources.rtShaders.rgs, L"GFX_NVAPI", std::to_wstring(GFX_NVAPI));
                    Shaders::AddDefine(resources.rtShaders.rgs, L"CONSTS_REGISTER", L"b0");   // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                    Shaders::AddDefine(resources.rtShaders.rgs, L"CONSTS_SPACE", L"space1");  // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                    Shaders::AddDefine(resources.rtShaders.rgs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                    Shaders::AddDefine(resources.rtShaders.rgs, L"RTXGI_COORDINATE_SYSTEM", std::to_wstring(RTXGI_COORDINATE_SYSTEM));
                    // (a hit's bounce light, and what lies past a ray's end, come from all the cascades)
                    Shaders::AddDefine(resources.rtShaders.rgs, L"RTXGI_DDGI_NUM_VOLUMES", std::to_wstring(numVolumes));
                    Shaders::AddDefine(resources.rtShaders.rgs, L"DDGI_CASCADES", resources.cascades ? L"1" : L"0");
                    // RTXGI_LIGHTS_ALL=1 (testing): a shadow ray to every light at a probe ray's hit
                    Shaders::AddDefine(resources.rtShaders.rgs, L"PROBE_LIGHTS_ALL", std::getenv("RTXGI_LIGHTS_ALL") ? L"1" : L"0");
                    CHECK(Shaders::Compile(d3d.shaderCompiler, resources.rtShaders.rgs), "compile DDGI probe tracing ray generation shader!\n", log);
                }

                // Load and compile the miss shader
                {
                    resources.rtShaders.miss.filepath = root + L"shaders/Miss.hlsl";
                    resources.rtShaders.miss.entryPoint = L"Miss";
                    resources.rtShaders.miss.exportName = L"DDGIProbeTraceMiss";
                    Shaders::AddDefine(resources.rtShaders.miss, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                    CHECK(Shaders::Compile(d3d.shaderCompiler, resources.rtShaders.miss), "compile DDGI probe tracing miss shader!\n", log);
                }

                // Add the hit group
                {
                    resources.rtShaders.hitGroups.emplace_back();

                    Shaders::ShaderRTHitGroup& group = resources.rtShaders.hitGroups[0];
                    group.exportName = L"DDGIProbeTraceHitGroup";

                    // Load and compile the CHS
                    group.chs.filepath = root + L"shaders/CHS.hlsl";
                    group.chs.entryPoint = L"CHS_GI";
                    group.chs.exportName = L"DDGIProbeTraceCHS";
                    Shaders::AddDefine(group.chs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                    CHECK(Shaders::Compile(d3d.shaderCompiler, group.chs), "compile DDGI probe tracing closest hit shader!\n", log);

                    // Load and compile the AHS
                    group.ahs.filepath = root + L"shaders/AHS.hlsl";
                    group.ahs.entryPoint = L"AHS_GI";
                    group.ahs.exportName = L"DDGIProbeTraceAHS";
                    Shaders::AddDefine(group.ahs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                    CHECK(Shaders::Compile(d3d.shaderCompiler, group.ahs), "compile DDGI probe tracing any hit shader!\n", log);

                    // Set the payload size
                    resources.rtShaders.payloadSizeInBytes = sizeof(PackedPayload);
                }

                // Load and compile the indirect lighting compute shader
                {
                    std::wstring shaderPath = root + L"shaders/IndirectCS.hlsl";
                    // (RTXGI_GATHER_SPARSE: the gather pass, then its fill-in and finishing passes, GATHER_SPARSE 1 to 3)
                    const auto setup = [&](Shaders::ShaderProgram& program, const wchar_t* sparse, const wchar_t* blockPass)
                    {
                        program.filepath = shaderPath.c_str();
                        program.entryPoint = L"CS";
                        program.targetProfile = L"cs_6_6";
                        Shaders::AddDefine(program, L"CONSTS_REGISTER", L"b0");   // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                        Shaders::AddDefine(program, L"CONSTS_SPACE", L"space1");  // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                        Shaders::AddDefine(program, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                        Shaders::AddDefine(program, L"RTXGI_COORDINATE_SYSTEM", std::to_wstring(RTXGI_COORDINATE_SYSTEM));
                        Shaders::AddDefine(program, L"RTXGI_DDGI_NUM_VOLUMES", std::to_wstring(numVolumes));
                        Shaders::AddDefine(program, L"DDGI_CASCADES", resources.cascades ? L"1" : L"0");
                        Shaders::AddDefine(program, L"THGP_DIM_X", L"8");
                        Shaders::AddDefine(program, L"THGP_DIM_Y", L"4");
                        Shaders::AddDefine(program, L"GATHER_SPARSE", GatherBlock() ? L"0" : sparse);
                        Shaders::AddDefine(program, L"GATHER_BLOCK", blockPass);
                        Shaders::AddDefine(program, L"GATHER_BLOCK_SIZE", std::to_wstring(g_gatherBlockSize));
                        if (const char* e = getenv("RTXGI_GATHER_TEST")) Shaders::AddDefine(program, L"GATHER_TEST", std::to_wstring(atoi(e)));
                        // (RTXGI_NO_VIS=1: no Chebyshev visibility weight in the gather, testing)
                        if (const char* e = getenv("RTXGI_NO_VIS")) if (atoi(e) != 0) Shaders::AddDefine(program, L"RTXGI_DDGI_VISIBILITY_TEST", L"0");
                    };
                    setup(resources.indirectCS, GatherSparse() ? L"1" : L"0", GatherBlock() ? L"1" : L"0");
                    CHECK(Shaders::Compile(d3d.shaderCompiler, resources.indirectCS), "compile indirect lighting compute shader!\n", log);
                    for (UINT pass = 0; (GatherSparse() || GatherBlock()) && pass < (GatherBlock() ? 1u : 2u); pass++)
                    {
                        setup(resources.indirectFillCS[pass], pass == 0 ? L"2" : L"3", GatherBlock() ? L"2" : L"0");
                        CHECK(Shaders::Compile(d3d.shaderCompiler, resources.indirectFillCS[pass]), "compile indirect lighting fill compute shader!\n", log);
                    }
                }

                // RTXGI_DX11_REF_CHECK: compile the Direct3D 11 path's shaders with this compiler, unmodified, as a check
                // that they are whole: the reference probe tracing shader (shaders/dx11) in its three passes, and the SDK's
                // probe update shaders under RTXGI_DDGI_SM50 with fixed registers. (DXC's lowest profile is cs_6_0: this
                // is not FXC's cs_5_0. tools/check-sm50.sh compiles the same to cs_5_0 with vkd3d-compiler.)
                if (std::getenv("RTXGI_DX11_REF_CHECK"))
                {
                    const auto check = [&](const std::string& name, const std::wstring& file, const wchar_t* entry, const std::vector<std::pair<std::wstring, std::wstring>>& defines)
                    {
                        Shaders::ShaderProgram program;
                        program.filepath = file;
                        program.entryPoint = entry;
                        program.targetProfile = L"cs_6_0";
                        Shaders::AddDefine(program, L"RTXGI_COORDINATE_SYSTEM", std::to_wstring(RTXGI_COORDINATE_SYSTEM));
                        for (const auto& define : defines) Shaders::AddDefine(program, define.first, define.second);
                        const bool ok = Shaders::Compile(d3d.shaderCompiler, program);
                        log << "Direct3D 11 path shader " << name << " (cs_6_0 with DXC): " << (ok ? "compiled, " + std::to_string(program.bytecode->GetBufferSize()) + " bytes" : std::string("FAILED")) << "\n";
                        program.Release();
                    };
                    for (int pass = 0; pass < 3; pass++)
                    {
                        check("trace pass " + std::to_string(pass), root + L"shaders/dx11/ProbeTraceCS_DX11.hlsl", L"CS", { { L"SW_TRACE_PASS", std::to_wstring(pass) } });
                    }
                    const std::wstring sdk = std::wstring(d3d.shaderCompiler.rtxgi.begin(), d3d.shaderCompiler.rtxgi.end()) + L"shaders/ddgi/";
                    const std::vector<std::pair<std::wstring, std::wstring>> fixed = {
                        { L"RTXGI_DDGI_SM50", L"1" }, { L"RTXGI_DDGI_SM50_SCHEDULE", L"1" }, { L"RTXGI_DDGI_BINDLESS_RESOURCES", L"0" }, { L"RTXGI_DDGI_SHADER_REFLECTION", L"1" },
                        { L"RTXGI_DDGI_USE_SHADER_CONFIG_FILE", L"0" }, { L"RTXGI_DDGI_RESOURCE_MANAGEMENT", L"0" }, { L"RTXGI_DDGI_DEBUG_PROBE_INDEXING", L"0" },
                        { L"RTXGI_DDGI_DEBUG_OCTAHEDRAL_INDEXING", L"0" }, { L"RTXGI_DDGI_DEBUG_BORDER_COPY_INDEXING", L"0" }, { L"RTXGI_PUSH_CONSTS_TYPE", L"1" }, { L"RTXGI_BINDLESS_TYPE", L"0" } };
                    auto blend = fixed;
                    blend.insert(blend.end(), { { L"RTXGI_DDGI_BLEND_RAYS_PER_PROBE", L"256" }, { L"RTXGI_DDGI_BLEND_SHARED_MEMORY", L"1" }, { L"RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY", L"0" } });
                    auto irradiance = blend, distance = blend;
                    irradiance.insert(irradiance.end(), { { L"RTXGI_DDGI_BLEND_RADIANCE", L"1" }, { L"RTXGI_DDGI_PROBE_NUM_TEXELS", L"8" }, { L"RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS", L"6" } });
                    distance.insert(distance.end(), { { L"RTXGI_DDGI_BLEND_RADIANCE", L"0" }, { L"RTXGI_DDGI_PROBE_NUM_TEXELS", L"16" }, { L"RTXGI_DDGI_PROBE_NUM_INTERIOR_TEXELS", L"14" } });
                    check("blend irradiance", sdk + L"ProbeBlendingCS.hlsl", L"DDGIProbeBlendingCS", irradiance);
                    check("blend distance", sdk + L"ProbeBlendingCS.hlsl", L"DDGIProbeBlendingCS", distance);
                    check("relocation", sdk + L"ProbeRelocationCS.hlsl", L"DDGIProbeRelocationCS", fixed);
                    check("relocation reset", sdk + L"ProbeRelocationCS.hlsl", L"DDGIProbeRelocationResetCS", fixed);
                    check("classification", sdk + L"ProbeClassificationCS.hlsl", L"DDGIProbeClassificationCS", fixed);
                    check("classification reset", sdk + L"ProbeClassificationCS.hlsl", L"DDGIProbeClassificationResetCS", fixed);
                }

                return true;
            }

            bool CreatePSOs(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                // Release existing PSOs
                SAFE_RELEASE(resources.rtpso);
                SAFE_RELEASE(resources.rtpsoInfo);
                SAFE_RELEASE(resources.indirectPSO);
                SAFE_RELEASE(resources.indirectFillPSO[0]); SAFE_RELEASE(resources.indirectFillPSO[1]);

                // Create the RTPSO
                CHECK(CreateRayTracingPSO(
                    d3d.device,
                    d3dResources.rootSignature,
                    resources.rtShaders,
                    &resources.rtpso,
                    &resources.rtpsoInfo),
                    "create DDGI RTPSO!\n", log);

                // The same ray generation shader as a compute shader, for software ray tracing
                CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders, 32, 1, resources.swCS, &resources.swPSO), "create DDGI software ray tracing PSO!\n", log);

                // Cluster LOD: probe rays on the cut's one BVH
                {
                    // RTXGI_SW_PROFILE (timing only): bit 0 no direct lighting (no shadow rays), bit 1 no irradiance from the probes
                    const char* profileEnv = getenv("RTXGI_SW_PROFILE");
                    const std::wstring profile = std::to_wstring(profileEnv ? atoi(profileEnv) : 0);
                    std::vector<std::pair<std::wstring, std::wstring>> defines = { { L"SW_PROFILE", profile }, { L"RTXGI_DDGI_SM50", d3d.dx11Compatible ? L"1" : L"0" }, { L"SW_CLUSTER_FLAT", L"1" }, { L"SW_DX11", d3d.dx11Compatible ? L"1" : L"0" }, { L"SW_CLUSTER_BAKED", d3d.clusterBaked ? L"1" : L"0" }, { L"SW_CLUSTER_ALPHA", std::to_wstring(d3d.clusterAlpha) } };
                    // RTXGI_SW_STATS=1: count the traversal's work per frame (logged per window, main.cpp)
                    const char* statsEnv = getenv("RTXGI_SW_STATS");
                    d3dResources.swRayStats = statsEnv && atoi(statsEnv) != 0;
                    const char* orderEnv = getenv("RTXGI_SW_RAY_ORDER");
                    if (orderEnv) d3d.swRayOrder = atoi(orderEnv) != 0;
                    // (2: the writes alone, the rays counted but not the traversal's work)
                    if (d3dResources.swRayStats)
                    {
                        if (atoi(statsEnv) != 2) defines.push_back({ L"SWK_STATS", L"1" });
                        defines.push_back({ L"SW_RAY_STATS", L"1" });
                    }
                    // Persistent threads (the default; RTXGI_SW_PERSISTENT=0 turns them off): each thread takes its next ray
                    // from a counter until the launch's rays are gone. Not with the stats, which share its UAV.
                    const char* persistentEnv = getenv("RTXGI_SW_PERSISTENT");
                    d3dResources.swPersistent = (!persistentEnv || atoi(persistentEnv) != 0) && !d3dResources.swRayStats;
                    if (d3dResources.swPersistent) defines.push_back({ L"SW_PERSISTENT", L"1" });
                    if (const char* e = getenv("RTXGI_RPF_TRACE_INACTIVE")) defines.push_back({ L"RPF_TRACE_INACTIVE", std::to_wstring(atoi(e)) });  // (testing)
                    if (const char* e = getenv("RTXGI_CYCLE_ROT")) defines.push_back({ L"RTXGI_DDGI_CYCLE_RAY_ROTATION", std::to_wstring(atoi(e)) });  // (testing)
                    // The voxel clipmap (prototype): the static scene's voxels, the moving instances' triangles
                    // (RTXGI_SW_VOXEL_OFFSET=<voxels>: a hit's shading point off the surface; RTXGI_SW_VOXEL_OWN=0: every ray from the finest level)
                    if (d3d.softwareVoxels)
                    {
                        defines.push_back({ L"SW_VOXELS", L"1" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_OFFSET")) defines.push_back({ L"SW_VOXEL_NORMAL_OFFSET", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_OWN")) defines.push_back({ L"SW_VOXEL_OWN_LEVEL", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_PLANES")) if (atof(e) > 0.0) { defines.push_back({ L"SW_VOXEL_PLANES", L"1" }); defines.push_back({ L"SW_VOXEL_PLANE_HALF", std::to_wstring(atof(e)) + L"f" }); }
                        if (const char* e = getenv("RTXGI_SW_VOXEL_TRISHADOW")) defines.push_back({ L"SW_VOXEL_TRI_SHADOW", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_HYBRID")) defines.push_back({ L"SW_VOXEL_HYBRID", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_CELLS")) defines.push_back({ L"SW_VOXEL_CELLS", std::to_wstring(atoi(e) != 0 ? 1 : 0) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SPLAT")) defines.push_back({ L"SW_VOXEL_SPLAT", std::to_wstring(atoi(e)) });
                        // (RTXGI_SW_VOXEL_EDGES=1: splats inside a surface that goes on opaque; RTXGI_SW_VOXEL_BGAUSS=L+1 [_MODE 1 box, 2
                        // Gaussian]: from level L out a brick a 3D Gaussian; RTXGI_SW_VOXEL_OCC=bits [_STRENGTH]: the neighbours' AO, micro shadow)
                        if (const char* e = getenv("RTXGI_SW_VOXEL_EDGES")) defines.push_back({ L"SW_VOXEL_SPLAT_EDGES", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BGAUSS")) defines.push_back({ L"SW_VOXEL_BRICK_GAUSS", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BGAUSS_MODE")) defines.push_back({ L"SW_VOXEL_BRICK_GAUSS_MODE", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BGAUSS_SUB")) defines.push_back({ L"SW_VOXEL_BRICK_GAUSS_SUB", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_OCC")) defines.push_back({ L"SW_VOXEL_OCC", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_OCC_STRENGTH")) defines.push_back({ L"SW_VOXEL_OCC_STRENGTH", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BACK_COS")) defines.push_back({ L"SW_VOXEL_BACK_COS", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_CONE_K")) defines.push_back({ L"SW_VOXEL_CONE_K", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SKIP")) defines.push_back({ L"SW_VOXEL_SKIP", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SKIP_ORIGIN")) defines.push_back({ L"SW_VOXEL_SKIP_ORIGIN", std::to_wstring(atoi(e)) });
                        // (RTXGI_SW_VOXEL_SWEEP=1: the probe rays' voxel hits from the sparse line sweep, ProbeTraceRGS.hlsl's ProbeSweep)
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SWEEP")) if (atoi(e) != 0) defines.push_back({ L"SW_VOXEL_SWEEP", L"1" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BACK_MODE")) defines.push_back({ L"SW_VOXEL_BACK_MODE", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_BEHIND")) defines.push_back({ L"SW_VOXEL_BEHIND", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SHADOW_SKIP")) defines.push_back({ L"SW_VOXEL_SHADOW_SKIP", std::to_wstring(atof(e)) + L"f" });
                        if (const char* e = getenv("RTXGI_SW_PROBE_NOSHADOW")) defines.push_back({ L"SW_PROBE_NO_SHADOW", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_PROBE_NOBOUNCE")) defines.push_back({ L"SW_PROBE_NO_BOUNCE", std::to_wstring(atoi(e)) });
                        if (LatticeRays()) defines.push_back({ L"RTXGI_DDGI_LATTICE_RAYS", L"1" });
                        // (ddgi.ac.rpfBlendThreshold: the change driven blend, ProbeTraceRGS.hlsl's RayGen)
                        if (resources.rpfChangeThreshold > 0.f)
                        {
                            defines.push_back({ L"RPF_CHANGE", L"1" });
                            defines.push_back({ L"RPF_CHANGE_THRESHOLD", std::to_wstring(resources.rpfChangeThreshold) + L"f" });
                        }
                        if (const char* e = getenv("RTXGI_SW_VOXEL_PLANE_DEPTH")) defines.push_back({ L"SW_VOXEL_PLANE_DEPTH", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_VOXEL_SUN")) defines.push_back({ L"SW_VOXEL_SUN_BAKED", std::to_wstring(atoi(e) != 0 ? 1 : 0) });
                    }
                    // RTXGI_SW_STACK=<cwbvh>,<top>: the traversal stacks' sizes (SWKernel.hlsl), for measuring
                    if (const char* stackEnv = getenv("RTXGI_SW_STACK"))
                    {
                        int bvh = 0, top = 0;
                        if (sscanf_s(stackEnv, "%d,%d", &bvh, &top) >= 1 && bvh > 0) defines.push_back({ L"SWK_STACK_SIZE", std::to_wstring(bvh) });
                        if (top > 0) defines.push_back({ L"SWK_TOP_STACK_SIZE", std::to_wstring(top) });
                    }
                    // Probe rays traced in coherent caps of 32 (SWRayOrderTable), for 256 rays a probe
                    if (d3d.swRayOrder)
                    {
                        defines.push_back({ L"SW_RAY_ORDER", L"256" });
                        defines.push_back({ L"SW_RAY_ORDER_ALL", SWRayOrderTable(256) });
                        defines.push_back({ L"SW_RAY_ORDER_FREE", SWRayOrderTable(256 - 32) });
                    }
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, resources.rtShaders.rgs.filepath, resources.rtShaders.rgs.entryPoint,
                        L"SWClusterCHS", L"SWClusterAHS", resources.rtShaders.miss.entryPoint, 32, 1, resources.swClusterFlatCS, &resources.swClusterFlatPSO, defines),
                        "create DDGI cluster LOD single BVH probe trace PSO!\n", log);
                    // RTXGI_SW_VOXEL_SWEEP=1: the sparse line sweep (ProbeTraceRGS.hlsl's ProbeSweep, its clear): the probe trace's
                    // bindings, without the persistent counter or the stats (its root UAV is the sweep's results)
                    // (or, the voxel sweep off, for split radiance cascades alone: its passes are of this family)
                    const bool sweepOn = getenv("RTXGI_SW_VOXEL_SWEEP") && atoi(getenv("RTXGI_SW_VOXEL_SWEEP")) != 0;
                    const bool srcCompile = !(getenv("RTXGI_SRC_COMPILE") && atoi(getenv("RTXGI_SRC_COMPILE")) == 0);
                    if (d3d.softwareVoxels && (sweepOn || srcCompile))
                    {
                        std::vector<std::pair<std::wstring, std::wstring>> sweepDefines;
                        for (const auto& define : defines)
                            if (define.first != L"SW_PERSISTENT" && define.first != L"SW_RAY_STATS" && define.first != L"SWK_STATS") sweepDefines.push_back(define);
                        sweepDefines.push_back({ L"SW_SWEEP_PASS", L"1" });
                        if (const char* e = getenv("RTXGI_SW_SWEEP_PROFILE")) sweepDefines.push_back({ L"SW_SWEEP_PROFILE", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_SWEEP_THICK")) sweepDefines.push_back({ L"SW_SWEEP_THICK", std::to_wstring(atoi(e)) });
                        if (const char* e = getenv("RTXGI_SW_SWEEP_BATCH")) sweepDefines.push_back({ L"SW_SWEEP_BATCH", std::to_wstring(atoi(e)) + L"u" });
                        // (then RTXGI_SW_C0_TEST's: cascade 0 by sweep vs march, ProbeTraceRGS.hlsl's C0*)
                        const wchar_t* entries[20] = { L"ProbeSweep", L"ProbeSweepClear", L"C0Clear", L"C0Count", L"C0Prefix", L"C0Scatter", L"C0Sweep", L"C0March", L"C0Compare", L"C0Truth", L"SrcTrace", L"SrcResolve", L"SrcLinks", L"SrcMerge", L"SrcSH", L"SrcGather", L"SrcCompact", L"SrcArgs", L"SrcTraceYoung", L"SrcTraceWorld" };
                        const UINT groups[20] = { 256, 64, 64, 256, 256, 256, 1024, 64, 64, 64, 64, 64, 64, 64, 64, 8, 64, 64, 64, 64 };
                        const UINT groupsY[20] = { 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 8, 1, 1, 1, 1 };
                        // (RTXGI_SRC: split radiance cascades, SplitRC.hlsl; its settings)
                        const bool srcOn = !(getenv("RTXGI_SRC_COMPILE") && atoi(getenv("RTXGI_SRC_COMPILE")) == 0);  // (always, so the UI can switch to it)
                        const char* srcInts[][2] = { { "RTXGI_SRC_NC", "SRC_NC" }, { "RTXGI_SRC_H0", "SRC_H0_LOG2" }, { "RTXGI_SRC_ALIVE", "SRC_ALIVE" }, { "RTXGI_SRC_NMAX", "SRC_NMAX" }, { "RTXGI_SRC_LODS", "SRC_LODS" }, { "RTXGI_SRC_SEG_LEVEL", "SRC_SEG_LEVEL" }, { "RTXGI_SRC_SEG_SKIP", "SRC_SEG_SKIP" }, { "RTXGI_SRC_PROFILE", "SRC_PROFILE" }, { "RTXGI_SRC_COHERENT", "SRC_COHERENT" }, { "RTXGI_SRC_AGG", "SRC_AGG" }, { "RTXGI_SRC_LISTS", "SRC_LISTS" }, { "RTXGI_SRC_PLANE", "SRC_PLANE" }, { "RTXGI_SRC_YOUNG_MAX", "SRC_YOUNG_MAX" }, { "RTXGI_SRC_YOUNG_RAYS", "SRC_YOUNG_RAYS" }, { "RTXGI_SRC_UNKNOWN", "SRC_UNKNOWN" }, { "RTXGI_SRC_DECAY", "SRC_DECAY" }, { "RTXGI_SRC_DECAY_CEIL", "SRC_DECAY_CEIL" }, { "RTXGI_SRC_WCAP", "SRC_WCAP" }, { "RTXGI_SRC_WORLD", "SRC_WORLD" }, { "RTXGI_SRC_WBACK_SOFT", "SRC_WBACK_SOFT" }, { "RTXGI_SRC_WBACK_N", "SRC_WBACK_N" }, { "RTXGI_SRC_WDECOR", "SRC_WDECOR" }, { "RTXGI_SRC_WRELOC", "SRC_WRELOC" }, { "RTXGI_SRC_WLIGHT_FIXED", "SRC_WLIGHT_FIXED" }, { "RTXGI_SRC_WJITTER", "SRC_WJITTER" }, { "RTXGI_SRC_WBEHIND", "SRC_WBEHIND" }, { "RTXGI_SRC_WVIS", "SRC_WVIS" }, { "RTXGI_SRC_WFRAC", "SRC_WFRAC" }, { "RTXGI_SRC_WNEW", "SRC_WNEW" }, { "RTXGI_SRC_WX", "SRC_WX" }, { "RTXGI_SRC_WY", "SRC_WY" }, { "RTXGI_SRC_FILL_N", "SRC_FILL_N" }, { "RTXGI_SRC_GATHER_SUM", "SRC_GATHER_SUM" }, { "RTXGI_SRC_FUSE_LINKS", "SRC_FUSE_LINKS" }, { "RTXGI_SRC_WARM", "SRC_WARM" }, { "RTXGI_SRC_DEBUG", "SRC_DEBUG" }, { "RTXGI_SRC_BOUNCE_LODS", "SRC_BOUNCE_LODS" }, { "RTXGI_SRC_STRIDE", "SRC_STRIDE" }, { "RTXGI_SRC_SH_IN_MERGE", "SRC_SH_IN_MERGE" }, { "RTXGI_SRC_NB_CASCADES", "SRC_NB_CASCADES" } };
                        for (const auto& e : srcInts) if (const char* v = getenv(e[0])) sweepDefines.push_back({ std::wstring(e[1], e[1] + strlen(e[1])), std::to_wstring(atoi(v)) + L"u" });
                        const char* srcFloats[][2] = { { "RTXGI_SRC_SPACING", "SRC_SPACING" }, { "RTXGI_SRC_L0", "SRC_L0" }, { "RTXGI_SRC_PX", "SRC_PX" }, { "RTXGI_SRC_CLAMP", "SRC_CLAMP" }, { "RTXGI_SRC_YOUNG_W", "SRC_YOUNG_W" }, { "RTXGI_SRC_PLANE_VAR", "SRC_PLANE_VAR" }, { "RTXGI_SRC_WBACK", "SRC_WBACK" }, { "RTXGI_SRC_WVIS_BIAS", "SRC_WVIS_BIAS" }, { "RTXGI_SRC_WVIS_VAR", "SRC_WVIS_VAR" } };
                        for (const auto& e : srcFloats) if (const char* v = getenv(e[0])) sweepDefines.push_back({ std::wstring(e[1], e[1] + strlen(e[1])), std::to_wstring(atof(v)) + L"f" });
                        if (const char* v = getenv("RTXGI_SRC_BOUNCE")) sweepDefines.push_back({ L"SRC_BOUNCE", std::to_wstring(atoi(v)) });
                        if (const char* v = getenv("RTXGI_SRC_BUDGET")) sweepDefines.push_back({ L"SRC_BUDGET", std::to_wstring(atoi(v)) });
                        if (getenv("RTXGI_SW_C0_TEST") && (atoi(getenv("RTXGI_SW_C0_TEST")) & 4)) sweepDefines.push_back({ L"C0_TRUTH", L"1" });
                        for (int pass = 0; pass < (srcOn ? 20 : 10); pass++)
                        {
                            CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, resources.rtShaders.rgs.filepath, entries[pass],
                                L"SWClusterCHS", L"SWClusterAHS", resources.rtShaders.miss.entryPoint, groups[pass], groupsY[pass], resources.swSweepCS[pass], &resources.swSweepPSO[pass], sweepDefines),
                                "create DDGI sparse line sweep PSO!\n", log);
                        }
                        resources.srcAvailable = resources.swSweepPSO[15] != nullptr && resources.swSweepPSO[18] != nullptr;
                    }
                }

                // The ray tracing proxy: probe rays against it, and its albedo bake
                {
                    const Shaders::ShaderRTHitGroup& group = resources.rtShaders.hitGroups[0];
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, resources.rtShaders.rgs.filepath, resources.rtShaders.rgs.entryPoint,
                        L"SWProxyCHS", L"SWProxyDitherAHS", resources.rtShaders.miss.entryPoint, SW_PROXY_PROBE_GROUP, 1, resources.swProxyCS, &resources.swProxyPSO, { { L"SW_PROXY", L"1" }, { L"SW_MERGED_VOLUMES", L"1" } }),
                        "create DDGI proxy probe trace PSO!\n", log);
                    const std::wstring clusterBakeFile = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end()) + L"shaders/ClusterBakeRGS.hlsl";
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, clusterBakeFile, L"ClusterAttrBake",
                        group.chs.entryPoint, group.ahs.entryPoint, resources.rtShaders.miss.entryPoint, 64, 1, resources.clusterBakeCS, &resources.clusterBakePSO),
                        "create the cluster LOD attribute bake PSO!\n", log);
                    const std::wstring file = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end()) + L"shaders/ProxyBakeRGS.hlsl";
                    // It projects each proxy level onto the full TinyBVH with the probe rays' hit shaders, within twice
                    // the level's simplification error
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, file, L"ProxyBake",
                        group.chs.entryPoint, group.ahs.entryPoint, resources.rtShaders.miss.entryPoint, 64, 1, resources.proxyBakeCS, &resources.proxyBakePSO,
                        { { L"SW_PROXY_ERROR", std::to_wstring(d3d.proxyError) + L"f" }, { L"SW_BAKE_FOOTPRINT", d3d.proxyBakeFootprint ? L"1" : L"0" } }),
                        "create the ray tracing proxy bake PSO!\n", log);
                    const wchar_t* weldEntries[3] = { L"ProxyWeldClear", L"ProxyWeld", L"ProxyWeldApply" };
                    for (int pass = 0; pass < 3; pass++)
                    {
                        CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, file, weldEntries[pass],
                            group.chs.entryPoint, group.ahs.entryPoint, resources.rtShaders.miss.entryPoint, 64, 1, resources.proxyWeldCS[pass], &resources.proxyWeldPSO[pass],
                            { { L"SW_PROXY_ERROR", std::to_wstring(d3d.proxyError) + L"f" } }), "create the ray tracing proxy shared point PSO!\n", log);
                        d3dResources.swProxyWeldPSO[pass] = resources.proxyWeldPSO[pass];
                    }
                    // The voxel clipmap's build and resolve (prototype)
                    if (d3d.softwareVoxels)
                    {
                        const std::wstring voxelFile = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end()) + L"shaders/VoxelizeRGS.hlsl";
                        const wchar_t* voxelEntries[15] = { L"VoxelBuild", L"VoxelResolve", L"VoxelDistX", L"VoxelDistY", L"VoxelDistZ", L"VoxelInject", L"VoxelBuildCells", L"VoxelBrickGauss", L"VoxelNeighbours", L"VoxelListClear", L"VoxelListCount", L"VoxelListPrefix", L"VoxelListScatter", L"VoxelSunClear", L"VoxelSunSweep" };
                        const auto envW = [](const char* name, const wchar_t* fallback) { const char* e = getenv(name); return e ? std::wstring(e, e + strlen(e)) : std::wstring(fallback); };
                        // (RTXGI_SW_VOXEL_THIN=0|1: the build's voxels a column of a triangle's dominant axis, VoxelizeRGS.hlsl)
                        const char* thinEnv = getenv("RTXGI_SW_VOXEL_THIN");
                        const std::wstring thin = thinEnv ? std::to_wstring(atoi(thinEnv)) : std::wstring(L"0");
                        for (int pass = 0; pass < 15; pass++)
                        {
                            CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, voxelFile, voxelEntries[pass],
                                group.chs.entryPoint, group.ahs.entryPoint, resources.rtShaders.miss.entryPoint, 64, 1, resources.voxelCS[pass], &resources.voxelPSO[pass],
                                { { L"SW_VOXEL_THIN", thin }, { L"SW_VOXEL_SPLAT_BUILD", (getenv("RTXGI_SW_VOXEL_SPLAT") && atoi(getenv("RTXGI_SW_VOXEL_SPLAT")) > 0) ? L"1" : L"0" }, { L"SW_VOXEL_SPLAT", getenv("RTXGI_SW_VOXEL_SPLAT") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_SPLAT"))) : std::wstring(L"0") }, { L"SW_VOXEL_BRICK_GAUSS_MODE", envW("RTXGI_SW_VOXEL_BGAUSS_MODE", L"1") }, { L"SW_VOXEL_BRICK_GAUSS_SUB", envW("RTXGI_SW_VOXEL_BGAUSS_SUB", L"4") } }),
                                "create the voxel clipmap PSO!\n", log);
                            d3dResources.swVoxelPSO[pass] = resources.voxelPSO[pass];
                        }
                    }
                }

            #ifdef GFX_NAME_OBJECTS
                resources.rtpso->SetName(L"DDGI RTPSO");
            #endif

                CHECK(CreateComputePSO(
                    d3d.device,
                    d3dResources.rootSignature,
                    resources.indirectCS,
                    &resources.indirectPSO),
                    "create indirect lighting PSO!\n", log);
                for (UINT pass = 0; (GatherSparse() || GatherBlock()) && pass < (GatherBlock() ? 1u : 2u); pass++)
                    CHECK(CreateComputePSO(d3d.device, d3dResources.rootSignature, resources.indirectFillCS[pass], &resources.indirectFillPSO[pass]), "create indirect lighting fill PSO!\n", log);
            #ifdef GFX_NAME_OBJECTS
                resources.indirectPSO->SetName(L"Indirect Lighting (DDGI) PSO");
            #endif

                return true;
            }

            bool CreateShaderTable(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                // The Shader Table layout is as follows:
                //    Entry 0:  DDGI Ray Generation Shader
                //    Entry 1:  DDGI Miss Shader
                //    Entry 2+: DDGI HitGroups
                // All shader records in the Shader Table must have the same size, so shader record size will be based on the largest required entry.
                // The entries must be aligned up to D3D12_RAYTRACING_SHADER_BINDING_TABLE_RECORD_BYTE_ALIGNMENT.
                // The CHS requires the largest entry:
                //   32 bytes for the shader identifier
                // +  8 bytes for descriptor table VA
                // +  8 bytes for sampler descriptor table VA
                // = 48 bytes ->> aligns to 64 bytes

                // Release the existing shader table
                resources.shaderTableSize = 0;
                SAFE_RELEASE(resources.shaderTable);

                uint32_t shaderIdSize = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;

                resources.shaderTableRecordSize = shaderIdSize;
                resources.shaderTableRecordSize += 8;              // descriptor table GPUVA
                resources.shaderTableRecordSize += 8;              // sampler descriptor table GPUVA
                resources.shaderTableRecordSize = ALIGN(D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT, resources.shaderTableRecordSize);

                // 2 + numHitGroups shader records in the table
                resources.shaderTableSize = (2 + static_cast<uint32_t>(resources.rtShaders.hitGroups.size())) * resources.shaderTableRecordSize;
                resources.shaderTableSize = ALIGN(D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT, resources.shaderTableSize);

                // Create the shader table upload buffer resource
                BufferDesc desc = { resources.shaderTableSize, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.shaderTableUpload), "create DDGI shader table upload buffer!", log);
            #ifdef GFX_NAME_OBJECTS
                resources.shaderTableUpload->SetName(L"DDGI Shader Table Upload");
            #endif

                // Create the shader table buffer resource
                desc = { resources.shaderTableSize, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.shaderTable), "create DDGI shader table!", log);
            #ifdef GFX_NAME_OBJECTS
                resources.shaderTable->SetName(L"DDGI Shader Table");
            #endif

                return true;
            }

            bool UpdateShaderTable(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                uint32_t shaderIdSize = D3D12_RAYTRACING_SHADER_RECORD_BYTE_ALIGNMENT;

                // Write shader table records
                uint8_t* pData = nullptr;
                D3D12_RANGE readRange = {};
                if (FAILED(resources.shaderTableUpload->Map(0, &readRange, reinterpret_cast<void**>(&pData)))) return false;

                // Entry 0: Ray Generation Shader and descriptor heap pointer
                memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.rtShaders.rgs.exportName.c_str()), shaderIdSize);
                *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize) = rtxgi::HeapStartGPU(d3dResources.srvDescHeap);
                resources.shaderTableRGSStartAddress = resources.shaderTable->GetGPUVirtualAddress();

                // Entry 1: Miss Shader
                pData += resources.shaderTableRecordSize;
                memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.rtShaders.miss.exportName.c_str()), shaderIdSize);
                resources.shaderTableMissTableStartAddress = resources.shaderTableRGSStartAddress + resources.shaderTableRecordSize;
                resources.shaderTableMissTableSize = resources.shaderTableRecordSize;

                // Entries 2+: Hit Groups and descriptor heap pointers
                for (uint32_t hitGroupIndex = 0; hitGroupIndex < static_cast<uint32_t>(resources.rtShaders.hitGroups.size()); hitGroupIndex++)
                {
                    pData += resources.shaderTableRecordSize;
                    memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.rtShaders.hitGroups[hitGroupIndex].exportName), shaderIdSize);
                    *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize) = rtxgi::HeapStartGPU(d3dResources.srvDescHeap);
                    *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize + 8) = rtxgi::HeapStartGPU(d3dResources.samplerDescHeap);
                }
                resources.shaderTableHitGroupTableStartAddress = resources.shaderTableMissTableStartAddress + resources.shaderTableMissTableSize;
                resources.shaderTableHitGroupTableSize = static_cast<uint32_t>(resources.rtShaders.hitGroups.size()) * resources.shaderTableRecordSize;

                // Unmap
                resources.shaderTableUpload->Unmap(0, nullptr);

                // Schedule a copy of the upload buffer to the device buffer
                d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(resources.shaderTable, 0, resources.shaderTableUpload, 0, resources.shaderTableSize);

                // Transition the default heap resource to generic read after the copy is complete
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = resources.shaderTable;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_GENERIC_READ;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;

                d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);

                return true;
            }

            void RayTraceVolumes(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
            {
            #ifdef GFX_PERF_MARKERS
                PIXBeginEvent(d3d.cmdList[d3d.frameIndex], PIX_COLOR(GFX_PERF_MARKER_GREEN), "Ray Trace DDGIVolumes");
            #endif

                // The ray tracing proxy takes the probe rays when on and built (it is built over a few frames)
                const bool proxyWanted = d3d.softwareRT && d3d.softwareProxy;
                bool proxy = false;

                // Set the descriptor heaps
                ID3D12DescriptorHeap* ppHeaps[] = { d3dResources.srvDescHeap, d3dResources.samplerDescHeap };
                d3d.cmdList[d3d.frameIndex]->SetDescriptorHeaps(_countof(ppHeaps), ppHeaps);

                // Set the root signature
                d3d.cmdList[d3d.frameIndex]->SetComputeRootSignature(d3dResources.rootSignature);

                // Update the root constants
                UINT offset = 0;
                GlobalConstants consts = d3dResources.constants;
                d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, AppConsts::GetNum32BitValues(), consts.app.GetData(), offset);
                offset += AppConsts::GetAlignedNum32BitValues();
                d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, PathTraceConsts::GetNum32BitValues(), consts.pt.GetData(), offset);
                offset += PathTraceConsts::GetAlignedNum32BitValues();
                d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, LightingConsts::GetNum32BitValues(), consts.lights.GetData(), offset);

                // Set the root parameter descriptor tables
            #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
                d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(2, rtxgi::HeapStartGPU(d3dResources.samplerDescHeap));
                d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(3, rtxgi::HeapStartGPU(d3dResources.srvDescHeap));
            #endif

                // Set the RTPSO
                if (!d3d.softwareRT) d3d.cmdList[d3d.frameIndex]->SetPipelineState1(resources.rtpso);

                if (proxyWanted) proxy = UpdateSoftwareProxy(d3d, d3dResources, resources.proxyBakePSO, *resources.log) && d3d.softwareProxy;

                // Cluster LOD: one BVH over the cut, rebuilt lazily on a worker thread (once one is live it takes the
                // probe rays over the proxy)
                bool clusters = false;
                if (d3d.softwareRT && d3d.softwareClusters && resources.swClusterFlatPSO)
                {
                    BakeClusterAttributes(d3d, d3dResources, resources.clusterBakePSO);
                    // (the cells were brought up to date before the top level was written: UpdateClusterCells)
                    clusters = d3dResources.swClusterFlatLive;


                    if (clusters) proxy = false;
                    // The voxel clipmap (prototype): a level per volume (cascade), by its index, sized by its probe spacing
                    if (clusters && d3d.softwareVoxels)
                    {
                        float spacings[8] = {};
                        UINT numLevels = 0;
                        for (size_t v = 0; v < resources.volumes.size(); v++)
                        {
                            if (!resources.volumes[v]) continue;
                            const DDGIVolume* volume = static_cast<const DDGIVolume*>(resources.volumes[v]);
                            const UINT index = volume->GetIndex();
                            if (index >= 8) continue;
                            const rtxgi::float3 s = volume->GetProbeSpacing();
                            spacings[index] = (std::max)(s.x, (std::max)(s.y, s.z));
                            numLevels = (std::max)(numLevels, index + 1);
                        }
                        // (one volume, no cascades: its spacing doubled a level up to 5 levels, as cascades would have them, so the
                        // voxels reach past the finest level's window: the probe rays march out through them)
                        if (numLevels == 1 && spacings[0] > 0.f) { for (UINT l = 1; l < 5u; l++) spacings[l] = spacings[0] * static_cast<float>(1u << l); numLevels = 5; }
                        UpdateSoftwareVoxels(d3d, d3dResources, spacings, numLevels);
                    }
                }
                // Describe the shader table
                D3D12_DISPATCH_RAYS_DESC desc = {};
                desc.RayGenerationShaderRecord.StartAddress = resources.shaderTableRGSStartAddress;
                desc.RayGenerationShaderRecord.SizeInBytes = resources.shaderTableRecordSize;

                desc.MissShaderTable.StartAddress = resources.shaderTableMissTableStartAddress;
                desc.MissShaderTable.SizeInBytes = resources.shaderTableMissTableSize;
                desc.MissShaderTable.StrideInBytes = resources.shaderTableRecordSize;

                desc.HitGroupTable.StartAddress = resources.shaderTableHitGroupTableStartAddress;
                desc.HitGroupTable.SizeInBytes = resources.shaderTableHitGroupTableSize;
                desc.HitGroupTable.StrideInBytes = resources.shaderTableRecordSize;

                // Barriers
                std::vector<D3D12_RESOURCE_BARRIER> barriers;
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;

                // RTXGI_SW_STATS: the counters cleared and bound for this frame's trace (the root UAV at u0, space3 is the
                // bakes'; no bake runs during the trace). The copy read back now is the one this frame slot made last time.
                // 6 counters, each spread over SW_RAY_STATS_SLOTS words (SoftwareRayGen.hlsl's: all the waves adding to one
                // word hung the GPU), summed here.
                const bool rayStats = clusters && d3dResources.swRayStats;
                const UINT SW_RAY_STATS_SLOTS = 32, rayStatsBytes = 6 * SW_RAY_STATS_SLOTS * 4;
                static bool rayStatsCopySource = false;
                if (rayStats)
                {
                    ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
                    if (!d3dResources.swRayStatsBuffer)
                    {
                        const UINT64 bytes = rayStatsBytes;
                        BufferDesc stats = { bytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        BufferDesc zero = { bytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                        BufferDesc readback = { bytes, 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                        CreateBuffer(d3d, stats, &d3dResources.swRayStatsBuffer);
                        CreateBuffer(d3d, zero, &d3dResources.swRayStatsZero); // (a new default heap buffer is zeroed)
                        for (UINT f = 0; f < MAX_FRAMES_IN_FLIGHT; f++) CreateBuffer(d3d, readback, &d3dResources.swRayStatsReadback[f]);
                    }
                    else
                    {
                        // Last time's counters from this slot: its frame has completed (its fence was waited for)
                        void* mapped = nullptr;
                        const D3D12_RANGE range = { 0, rayStatsBytes };
                        if (d3dResources.swRayStatsReadback[d3d.frameIndex] && SUCCEEDED(d3dResources.swRayStatsReadback[d3d.frameIndex]->Map(0, &range, &mapped)))
                        {
                            const UINT* words = static_cast<const UINT*>(mapped);
                            uint64_t v[6] = {};
                            for (UINT k = 0; k < 6; k++) for (UINT s = 0; s < SW_RAY_STATS_SLOTS; s++) v[k] += words[k * SW_RAY_STATS_SLOTS + s];
                            if (v[0] != 0u)
                            {
                                for (int k = 0; k < 5; k++) d3dResources.swRayStatsWindow[k] += v[k];
                                d3dResources.swRayStatsWindow[5]++;
                                d3dResources.swRayStatsRays += v[5];
                            }
                            const D3D12_RANGE none = { 0, 0 };
                            d3dResources.swRayStatsReadback[d3d.frameIndex]->Unmap(0, &none);
                        }
                    }
                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = d3dResources.swRayStatsBuffer;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    if (rayStatsCopySource)
                    {
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                        cmd->ResourceBarrier(1, &b);
                    }
                    cmd->CopyBufferRegion(d3dResources.swRayStatsBuffer, 0, d3dResources.swRayStatsZero, 0, rayStatsBytes);
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    cmd->ResourceBarrier(1, &b);
                    cmd->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swRayStatsBuffer->GetGPUVirtualAddress());
                }

                // RTXGI_SW_PERSISTENT: the ray counters zeroed for this frame's launches, a 256 byte slot each (volume, repeat),
                // so that no barrier is needed between the volumes' launches
                const UINT SW_PERSISTENT_SLOTS = 64;
                const bool persistent = clusters && d3dResources.swPersistent;
                // (RTXGI_SW_PROBE_LIST: 1 a probe's rays side by side, 2 (default) the probes side by side (32 probes' ray k
                // in a wave), 0 off; prioritised updates only, the dispatch's every probe otherwise)
                static const uint32_t probeListMode = getenv("RTXGI_SW_PROBE_LIST") ? static_cast<uint32_t>(atoi(getenv("RTXGI_SW_PROBE_LIST"))) : 2u;
                const uint32_t probeList = (persistent && resources.acActive && !resources.srcActive && resources.probeSchedules.size() >= resources.selectedVolumes.size()) ? probeListMode : 0u;
                if (persistent)
                {
                    ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
                    const UINT64 bytes = SW_PERSISTENT_SLOTS * 256;
                    // RTXGI_SW_PROBE_LIST (prioritised updates): each volume's scheduled probes in a list after the
                    // counters, its slot's header (counter 0, the list's offset from the slot, its count, 1: on), so
                    // the threads take only those probes' rays, not every probe's (a skipped one's read and dropped)
                    const UINT64 listBytes = 8ull * 65536ull * 4ull;
                    resources.probeListCount.assign(resources.selectedVolumes.size(), 0u);
                    // (the lists share the buffer: a volume's room, 65536 entries each of 8, or all of it for one; a probe
                    // that starts again wants every slice, 32 entries at 8 rays a frame)
                    const uint32_t listCap = static_cast<uint32_t>(8u * 65536u / (std::max)(static_cast<size_t>(1), (std::min)(resources.selectedVolumes.size(), static_cast<size_t>(8))));
                    if (probeList && !d3dResources.swProbeListUpload)
                    {
                        BufferDesc up = { (bytes + listBytes) * MAX_FRAMES_IN_FLIGHT, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                        D3D12_RANGE none = {};
                        if (!CreateBuffer(d3d, up, &d3dResources.swProbeListUpload) || FAILED(d3dResources.swProbeListUpload->Map(0, &none, reinterpret_cast<void**>(&d3dResources.swProbeListPtr))))
                            d3dResources.swProbeListPtr = nullptr;
                    }
                    const bool listNow = probeList && d3dResources.swProbeListPtr;
                    if (listNow)
                    {
                        UINT8* image = d3dResources.swProbeListPtr + (bytes + listBytes) * d3d.frameIndex;
                        memset(image, 0, static_cast<size_t>(bytes));
                        uint32_t* list = reinterpret_cast<uint32_t*>(image + bytes);
                        for (UINT v = 0; v < static_cast<UINT>(resources.selectedVolumes.size()) && v < 8u; v++)
                        {
                            const DDGIVolume* volume = static_cast<const DDGIVolume*>(resources.selectedVolumes[v]);
                            const UINT vi = volume->GetIndex();
                            if (vi >= resources.probeSchedules.size()) continue;
                            const Resources::ProbeSchedule& ps = resources.probeSchedules[vi];
                            const rtxgi::int3 pc = volume->GetProbeCounts();
                            const rtxgi::int3 o = volume->GetDesc().movementType != EDDGIVolumeMovementType::Default ? volume->GetScrollOffsets() : rtxgi::int3{ 0, 0, 0 };
                            const uint32_t ppp = static_cast<uint32_t>(pc.x * pc.z), n = static_cast<uint32_t>(pc.x * pc.y * pc.z);
                            uint32_t* dst = list + v * listCap;
                            uint32_t count = 0;
                            // (ddgi.ac.raysPerFrame k: an entry is k rays, ray j * stride + slice; this frame's slice for
                            // every probe, all slices for a new one)
                            const uint32_t numRays = static_cast<uint32_t>(volume->GetDesc().probeNumRays);
                            const uint32_t k = resources.acRaysPerFrame ? (std::min)(resources.acRaysPerFrame, numRays) : 0u;
                            const uint32_t stride = k ? (std::max)(numRays / k, 1u) : 1u;
                            const uint32_t slice = static_cast<uint32_t>(resources.acRpfFrame % stride);
                            // RTXGI_SW_LINES: an entry a line of probes along one of the lattice's lines (its first probe, the line in
                            // the top byte; list mode 3: ProbeTraceRGS.hlsl's ProbeLineGen): k / 2 lines a frame, each every probe's
                            // rays along +d and -d; a new probe's every line
                            if (k && SWLines() && numRays == 256u)
                            {
                                const uint32_t perFrame = (std::max)(k / 2u, 1u), lineStride = (std::max)(128u / perFrame, 1u);
                                const uint32_t lineSlice = static_cast<uint32_t>(resources.acRpfFrame % lineStride);
                                const auto inside = [&](int x, int y, int z) { return x >= 0 && y >= 0 && z >= 0 && x < pc.x && y < pc.y && z < pc.z; };
                                const auto entryOf = [&](uint32_t l, int x, int y, int z) -> uint32_t
                                {
                                    const int* dd = c_DDGILatticeLine256[l];
                                    while (inside(x - dd[0], y - dd[1], z - dd[2])) { x -= dd[0]; y -= dd[1]; z -= dd[2]; }
                                    const uint32_t L = static_cast<uint32_t>(x + pc.x * (z + pc.z * y));
                                    return (L % ppp) | ((L / ppp) << 16) | (l << 24);
                                };
                                std::vector<uint8_t> frameLine(128, 0);
                                for (uint32_t j = 0; j < perFrame; j++)
                                {
                                    const uint32_t l = j * lineStride + lineSlice;
                                    if (l >= 128u) continue;
                                    frameLine[l] = 1;
                                    const int* dd = c_DDGILatticeLine256[l];
                                    for (int y = 0; y < pc.y; y++) for (int z = 0; z < pc.z; z++) for (int x = 0; x < pc.x && count < listCap; x++)
                                        if (!inside(x - dd[0], y - dd[1], z - dd[2])) dst[count++] = entryOf(l, x, y, z);
                                }
                                std::unordered_set<uint32_t> seen;
                                for (uint32_t L = 0; L < n && count < listCap; L++)
                                {
                                    const int x = static_cast<int>(L % pc.x), z = static_cast<int>((L / pc.x) % pc.z), y = static_cast<int>(L / ppp);
                                    const uint32_t s = ScheduleProbeIndex(((x + o.x) % pc.x + pc.x) % pc.x, ((y + o.y) % pc.y + pc.y) % pc.y, ((z + o.z) % pc.z + pc.z) % pc.z, pc);
                                    if (s >= ps.mode.size() || ps.mode[s] != PROBE_NEW) continue;
                                    for (uint32_t l = 0; l < 128u && count < listCap; l++)
                                    {
                                        if (frameLine[l]) continue;
                                        const uint32_t e = entryOf(l, x, y, z);
                                        if (seen.insert(e).second) dst[count++] = e;
                                    }
                                }
                            }
                            else
                            for (uint32_t L = 0; L < n && count < listCap; L++)
                            {
                                // (the launch's probe L, at its scrolled place in storage, as the trace finds it)
                                const int x = static_cast<int>(L % pc.x), z = static_cast<int>((L / pc.x) % pc.z), y = static_cast<int>(L / ppp);
                                const uint32_t s = ScheduleProbeIndex(((x + o.x) % pc.x + pc.x) % pc.x, ((y + o.y) % pc.y + pc.y) % pc.y, ((z + o.z) % pc.z + pc.z) % pc.z, pc);
                                if (s >= ps.mode.size() || ps.mode[s] == PROBE_SKIP) continue;
                                const uint32_t e = (L % ppp) | ((L / ppp) << 16);
                                if (k && ps.mode[s] == PROBE_NEW) { for (uint32_t c = 0; c < stride && count < listCap; c++) dst[count++] = e | (c << 24); }
                                else dst[count++] = e | ((k ? ps.rpfSlice[s] : slice) << 24);
                            }
                            const UINT slot = (v * 8u) % SW_PERSISTENT_SLOTS;
                            uint32_t* header = reinterpret_cast<uint32_t*>(image + slot * 256u);
                            header[1] = static_cast<uint32_t>(bytes + v * listCap * 4u - slot * 256u);
                            header[2] = count;
                            header[3] = (k && SWLines() && numRays == 256u) ? 3u : probeList;  // (3: lines)
                            header[4] = k;
                            header[5] = stride;
                            // (RTXGI_SW_SEGMENTS: this slot the segments, the next the rays' results from them, word 6 the pass)
                            if (k && SWSegments() && !SWLines() && numRays == 256u && slot + 1u < SW_PERSISTENT_SLOTS)
                            {
                                header[6] = 1u;
                                uint32_t* second = reinterpret_cast<uint32_t*>(image + (slot + 1u) * 256u);
                                for (int w = 1; w < 6; w++) second[w] = header[w];
                                second[1] = header[1] - 256u;
                                second[6] = 2u;
                            }
                            resources.probeListCount[v] = count;
                        }
                    }
                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    if (!d3dResources.swPersistentCounter)
                    {
                        BufferDesc counter = { bytes + listBytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        BufferDesc zero = { bytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                        CreateBuffer(d3d, counter, &d3dResources.swPersistentCounter);
                        CreateBuffer(d3d, zero, &d3dResources.swPersistentZero); // (a new default heap buffer is zeroed)
                    }
                    else
                    {
                        b.Transition.pResource = d3dResources.swPersistentCounter;
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                        cmd->ResourceBarrier(1, &b);
                    }
                    if (listNow)
                    {
                        // (the counters and headers, then each volume's list as far as it is used)
                        const UINT64 src = (bytes + listBytes) * d3d.frameIndex;
                        cmd->CopyBufferRegion(d3dResources.swPersistentCounter, 0, d3dResources.swProbeListUpload, src, bytes);
                        for (UINT v = 0; v < static_cast<UINT>(resources.probeListCount.size()); v++)
                        {
                            const UINT64 at = bytes + static_cast<UINT64>(v) * listCap * 4ull;
                            if (resources.probeListCount[v] == 0) continue;
                            cmd->CopyBufferRegion(d3dResources.swPersistentCounter, at, d3dResources.swProbeListUpload, src + at, resources.probeListCount[v] * 4ull);
                        }
                    }
                    else cmd->CopyBufferRegion(d3dResources.swPersistentCounter, 0, d3dResources.swPersistentZero, 0, bytes);
                    b.Transition.pResource = d3dResources.swPersistentCounter;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                    cmd->ResourceBarrier(1, &b);
                }

                // Proxy probe rays: one launch for all the volumes when their indices run on and their ray dispatch sizes
                // match (the cascades do), their planes stacked in z (SW_MERGED_VOLUMES); separate launches leave the
                // GPU idle between them
                bool mergedVolumes = proxy && resources.selectedVolumes.size() > 1;
                if (mergedVolumes)
                {
                    UINT w0, h0, d0;
                    resources.selectedVolumes[0]->GetRayDispatchDimensions(w0, h0, d0);
                    for (UINT i = 1; i < static_cast<UINT>(resources.selectedVolumes.size()) && mergedVolumes; i++)
                    {
                        UINT w, h, d;
                        resources.selectedVolumes[i]->GetRayDispatchDimensions(w, h, d);
                        mergedVolumes = (w == w0 && h == h0 && d == d0) && resources.selectedVolumes[i]->GetIndex() == resources.selectedVolumes[0]->GetIndex() + i;
                    }
                }

                // RTXGI_SW_VOXEL_SWEEP: the sparse line sweep before the trace (ProbeTraceRGS.hlsl's ProbeSweep): its results
                // cleared, then per volume a thread group per (ray, level of its 3), each probe's nearest voxel hit kept
                if (clusters && d3d.softwareVoxels && resources.swSweepPSO[0] && resources.swSweepPSO[1] && d3dResources.swVoxels)
                {
                    ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
                    const UINT64 SWEEP_BYTES = 6ull * 256ull * 2048ull * 4ull;  // (volumes, rays, probes: ProbeSweep's layout)
                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    if (!d3dResources.swSweepHits)
                    {
                        BufferDesc sweepDesc = { SWEEP_BYTES, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                        if (CreateBuffer(d3d, sweepDesc, &d3dResources.swSweepHits))
                        {
                            d3dResources.swSweepHits->SetName(L"Software RT Sparse Sweep Hits");
                            CreateRawSRV(d3d, d3dResources, d3dResources.swSweepHits, d3dResources.swFixedSlot + 6);
                            CreateRawSRV(d3d, d3dResources, d3dResources.swSweepHits, d3dResources.swProxyRootSlot + 23);
                        }
                    }
                    // RTXGI_SW_C0_TEST: cascade 0 of a screen-placed radiance cascade instead (ProbeTraceRGS.hlsl's C0*): a probe
                    // per 4 x 4 pixel tile, 16 directions shared this frame; 1: by sweep, 2: by march, 3: both and their agreement
                    // (with RTXGI_TRACE_REPEAT=0 the probe trace's time is the test's alone)
                    static const int c0Mode = getenv("RTXGI_SW_C0_TEST") ? atoi(getenv("RTXGI_SW_C0_TEST")) : 0;
                    static const int c0Skip = getenv("RTXGI_SW_C0_SKIP") ? atoi(getenv("RTXGI_SW_C0_SKIP")) : 0; // (timing: 1 no sweep walk, 2 no march, 4 no sort)
                    if (c0Mode != 0 && resources.swSweepPSO[8] && !resources.selectedVolumes.empty())
                    {
                        const UINT64 C0_PMAX = 129600, C0_DIRS = 16, C0_LIST_OFF = 18962176, C0_BYTES = 77022976, C0_STATS_OFF = 299520;
                        if (!d3dResources.swC0)
                        {
                            BufferDesc c0Desc = { C0_BYTES, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                            BufferDesc readback = { 128, 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                            if (CreateBuffer(d3d, c0Desc, &d3dResources.swC0)) d3dResources.swC0->SetName(L"Software RT Cascade 0 Test");
                            for (UINT f = 0; f < MAX_FRAMES_IN_FLIGHT; f++) CreateBuffer(d3d, readback, &d3dResources.swC0Readback[f]);
                        }
                        if (d3dResources.swC0)
                        {
                            // (the agreement this slot's last frame counted)
                            if ((c0Mode & 3) == 3 && d3dResources.swC0Readback[d3d.frameIndex])
                            {
                                void* mapped = nullptr;
                                D3D12_RANGE range = { 0, 128 };
                                if (SUCCEEDED(d3dResources.swC0Readback[d3d.frameIndex]->Map(0, &range, &mapped)))
                                {
                                    const UINT* v = static_cast<const UINT*>(mapped);
                                    if (v[0] > 0) { for (int k = 0; k < 19; k++) d3dResources.swC0Window[k] += v[k]; d3dResources.swC0Window[19]++; }
                                    D3D12_RANGE none = { 0, 0 };
                                    d3dResources.swC0Readback[d3d.frameIndex]->Unmap(0, &none);
                                }
                            }
                            D3D12_RESOURCE_BARRIER uavC0 = {};
                            uavC0.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavC0.UAV.pResource = d3dResources.swC0;
                            cmd->SetComputeRoot32BitConstants(1, DDGIRootConstants::GetNum32BitValues(), resources.selectedVolumes[0]->GetRootConstants().GetData(), 0);
                            cmd->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swC0->GetGPUVirtualAddress());
                            const UINT nodes = d3dResources.swClusterFlatNodesIndex;
                            DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[2], static_cast<UINT>(C0_LIST_OFF / 4), 1, 1, 64, 1, nodes);
                            cmd->ResourceBarrier(1, &uavC0);
                            DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[3], static_cast<UINT>(C0_PMAX), 1, 1, 256, 1, nodes);
                            cmd->ResourceBarrier(1, &uavC0);
                            if (c0Mode & 1)
                            {
                                DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[4], 256, 1, 1, 256, 1, nodes);
                                cmd->ResourceBarrier(1, &uavC0);
                                if (!(c0Skip & 4)) DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[5], static_cast<UINT>(C0_PMAX), 1, 1, 256, 1, nodes);
                                cmd->ResourceBarrier(1, &uavC0);
                                if (!(c0Skip & 1)) DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[6], static_cast<UINT>(C0_DIRS * 6 * 2 * 1024), 1, 1, 1024, 1, nodes);
                                cmd->ResourceBarrier(1, &uavC0);
                            }
                            if (c0Mode & 2)
                            {
                                if (!(c0Skip & 2)) DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[7], static_cast<UINT>(C0_PMAX * C0_DIRS), 1, 1, 64, 1, nodes);
                                cmd->ResourceBarrier(1, &uavC0);
                            }
                            if ((c0Mode & 3) == 3 && d3dResources.swC0Readback[d3d.frameIndex])
                            {
                                if ((c0Mode & 4) && resources.swSweepPSO[9])
                                {
                                    DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[9], static_cast<UINT>(C0_PMAX * C0_DIRS), 1, 1, 64, 1, nodes);
                                    cmd->ResourceBarrier(1, &uavC0);
                                }
                                DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[8], static_cast<UINT>(C0_PMAX * C0_DIRS), 1, 1, 64, 1, nodes);
                                b.Transition.pResource = d3dResources.swC0;
                                b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                cmd->ResourceBarrier(1, &b);
                                cmd->CopyBufferRegion(d3dResources.swC0Readback[d3d.frameIndex], 0, d3dResources.swC0, C0_STATS_OFF, 128);
                                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                cmd->ResourceBarrier(1, &b);
                            }
                        }
                    }
                    // RTXGI_SRC=1: split radiance cascades (SplitRC.hlsl) in place of the volumes: their buffer (its size as
                    // SplitRC.hlsl lays it out), then the frame's passes; the volumes' own trace, blend and gather are skipped
                    const bool srcOn = resources.srcRequested;
                    resources.srcActive = false;
                    if (srcOn && c0Mode == 0 && resources.swSweepPSO[15])
                    {
                        static const UINT64 srcNC = getenv("RTXGI_SRC_NC") ? atoi(getenv("RTXGI_SRC_NC")) : 4;
                        // (RTXGI_SRC_WORLD=1: world space cascades, SplitRC.hlsl's SRC_WORLD: cascade j 2^-j of H0's slots,
                        // not 4^-j, 24 B accumulators, no young pixels unless asked)
                        static const bool srcWorld = getenv("RTXGI_SRC_WORLD") && atoi(getenv("RTXGI_SRC_WORLD")) != 0;
                        static const UINT64 srcH0 = 1ull << (getenv("RTXGI_SRC_H0") ? atoi(getenv("RTXGI_SRC_H0")) : (srcWorld ? 14 : 16));
                        auto srcH = [&](UINT64 j) { return srcWorld ? (srcH0 >> j) : (srcH0 >> (2 * j)); };
                        const UINT64 accBytes = srcWorld ? 24 : 20;
                        UINT64 srcBytes = 256;
                        for (UINT64 j = 0; j < srcNC; j++) srcBytes += srcH(j) * (16 + 32) + srcH(j) * (32ull << (2 * j)) * (16 + accBytes + 8);
                        srcBytes += srcH0 * 64;
                        for (UINT64 j = 0; j < srcNC; j++) srcBytes += srcH(j) * 4;  // (the live lists)
                        srcBytes += 4ull * (getenv("RTXGI_SRC_YOUNG_MAX") ? atoi(getenv("RTXGI_SRC_YOUNG_MAX")) : (srcWorld ? 0 : 16384));  // (the young pixels)
                        srcBytes += srcH0 * (srcWorld ? 32 : 16);  // (cascade 0 probes' planes, or world, their records)
                        if (!d3dResources.swSrc)
                        {
                            BufferDesc srcDesc = { srcBytes, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
                            BufferDesc readback = { 64, 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                            if (CreateBuffer(d3d, srcDesc, &d3dResources.swSrc)) d3dResources.swSrc->SetName(L"Split Radiance Cascades");
                            for (UINT f = 0; f < MAX_FRAMES_IN_FLIGHT; f++) CreateBuffer(d3d, readback, &d3dResources.swSrcReadback[f]);
                            *resources.log << "\nSplit radiance cascades: " << srcNC << " cascades, " << (srcBytes >> 20) << " MiB";
                        }
                        if (d3dResources.swSrc)
                        {
                            // (the counts this slot's last frame made: failed inserts, live probes per cascade)
                            if (d3dResources.swSrcReadback[d3d.frameIndex])
                            {
                                void* mapped = nullptr;
                                D3D12_RANGE range = { 0, 64 };
                                if (SUCCEEDED(d3dResources.swSrcReadback[d3d.frameIndex]->Map(0, &range, &mapped)))
                                {
                                    const UINT* v = static_cast<const UINT*>(mapped);
                                    if (v[1] > 0) { for (int k = 0; k < 7; k++) d3dResources.swSrcWindow[k] += v[k]; d3dResources.swSrcWindow[7]++; }
                                    D3D12_RANGE none = { 0, 0 };
                                    d3dResources.swSrcReadback[d3d.frameIndex]->Unmap(0, &none);
                                }
                            }
                            resources.srcActive = true;
                            D3D12_RESOURCE_BARRIER uavSrc = {};
                            uavSrc.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavSrc.UAV.pResource = d3dResources.swSrc;
                            cmd->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swSrc->GetGPUVirtualAddress());
                            const UINT nodes = d3dResources.swClusterFlatNodesIndex;
                            uint32_t rootConsts[8] = {};
                            memcpy(rootConsts, resources.selectedVolumes.empty() ? rootConsts : resources.selectedVolumes[0]->GetRootConstants().GetData(), DDGIRootConstants::GetSizeInBytes());
                            cmd->SetComputeRoot32BitConstants(1, DDGIRootConstants::GetNum32BitValues(), rootConsts, 0);
                            // (a linear launch of n threads: rows of 2^20)
                            auto linear = [&](ID3D12PipelineState* pso, UINT64 n)
                            {
                                const UINT width = static_cast<UINT>((std::min)(n, 1ull << 20));
                                DispatchSoftwareRays(d3d, d3dResources, pso, width, static_cast<UINT>((n + width - 1) / width), 1, 64, 1, nodes);
                                cmd->ResourceBarrier(1, &uavSrc);
                            };
                            // (RTXGI_SRC_SKIP, timing: 1 no trace, 2 no resolve, 4 no links or merge, 8 no SH, 16 no gather)
                            static const int srcSkip = getenv("RTXGI_SRC_SKIP") ? atoi(getenv("RTXGI_SRC_SKIP")) : 0;
                            static const bool srcLists = !(getenv("RTXGI_SRC_LISTS") && atoi(getenv("RTXGI_SRC_LISTS")) == 0);
                            static const bool shInMerge = !(getenv("RTXGI_SRC_SH_IN_MERGE") && atoi(getenv("RTXGI_SRC_SH_IN_MERGE")) == 0);
                            static const UINT stride = getenv("RTXGI_SRC_STRIDE") ? (std::max)(1, atoi(getenv("RTXGI_SRC_STRIDE"))) : 4;
                            auto setCascade = [&](int j)
                            {
                                rootConsts[0] = static_cast<uint32_t>(j);
                                cmd->SetComputeRoot32BitConstants(1, DDGIRootConstants::GetNum32BitValues(), rootConsts, 0);
                            };
                            // (SRC_LISTS: a pass over cascade j's live probes, its size from SrcArgs, args k: its bins', k + 1 its probes')
                            auto indirect = [&](ID3D12PipelineState* pso, UINT args)
                            {
                                const UINT consts[4] = { 1u << 20, 1u << 12, 1u, nodes };
                                cmd->SetComputeRoot32BitConstants(d3dResources.swRootParamIndex, 4, consts, 0);
                                cmd->SetPipelineState(pso);
                                cmd->ExecuteIndirect(d3dResources.swSrcDispatchSig, 1, d3dResources.swSrcArgs, args * 12ull, nullptr, 0);
                                cmd->ResourceBarrier(1, &uavSrc);
                            };
                            if (srcLists && !d3dResources.swSrcArgs)
                            {
                                BufferDesc argsDesc = { 256, 0, EHeapType::DEFAULT, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_FLAG_NONE };
                                CreateBuffer(d3d, argsDesc, &d3dResources.swSrcArgs);
                                D3D12_INDIRECT_ARGUMENT_DESC arg = {};
                                arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
                                D3D12_COMMAND_SIGNATURE_DESC sigDesc = {};
                                sigDesc.ByteStride = 12;
                                sigDesc.NumArgumentDescs = 1;
                                sigDesc.pArgumentDescs = &arg;
                                d3d.device->CreateCommandSignature(&sigDesc, nullptr, IID_PPV_ARGS(&d3dResources.swSrcDispatchSig));
                            }
                            const bool lists = srcLists && d3dResources.swSrcArgs && d3dResources.swSrcDispatchSig && resources.swSweepPSO[17];

                            // (its passes timed on the volumes' idle stats: Blend the trace, Relocate the compaction, resolve and
                            // links, Classify the merge, Variability the SH, Lighting the gather)
                            GPU_TIMESTAMP_BEGIN(resources.blendStat->GetGPUQueryBeginIndex());
                            const UINT tile = 4 * stride;
                            if (srcWorld)
                            {
                                // (world: a thread a probe and bin of the frame's share, over every LOD's cascades:
                                // SplitRC.hlsl's SrcTraceWorld, its grids' sizes at most, SrcWorldDims)
                                static const UINT64 worldThreads = []()
                                {
                                    const UINT64 nc = getenv("RTXGI_SRC_NC") ? atoi(getenv("RTXGI_SRC_NC")) : 4;
                                    const UINT64 lods = getenv("RTXGI_SRC_LODS") ? atoi(getenv("RTXGI_SRC_LODS")) : 5;
                                    const UINT64 frac = getenv("RTXGI_SRC_WFRAC") ? atoi(getenv("RTXGI_SRC_WFRAC")) : 4;
                                    UINT64 dx = getenv("RTXGI_SRC_WX") ? atoi(getenv("RTXGI_SRC_WX")) : 16, dy = getenv("RTXGI_SRC_WY") ? atoi(getenv("RTXGI_SRC_WY")) : 8;
                                    UINT64 n = 0;
                                    for (UINT64 j = 0; j < nc; j++)
                                    {
                                        n += dx * dy * dx * ((32ull << (2 * j)) / frac);
                                        dx = ((dx + 1) >> 1) + 2; dy = ((dy + 1) >> 1) + 2;
                                    }
                                    return n * lods;
                                }();
                                if (!(srcSkip & 1)) linear(resources.swSweepPSO[19], worldThreads);
                            }
                            else if (!(srcSkip & 1)) linear(resources.swSweepPSO[10], 16ull * ((d3d.width + tile - 1) / tile) * ((d3d.height + tile - 1) / tile));
                            // (the young probes' catch-up rays: the pixels the last gather listed, SRC_YOUNG_RAYS each)
                            static const UINT youngMax = getenv("RTXGI_SRC_YOUNG_MAX") ? atoi(getenv("RTXGI_SRC_YOUNG_MAX")) : (srcWorld ? 0 : 16384);
                            static const UINT youngRays = getenv("RTXGI_SRC_YOUNG_RAYS") ? atoi(getenv("RTXGI_SRC_YOUNG_RAYS")) : 8;
                            if (!(srcSkip & 1) && youngMax > 0 && resources.srcCatchUp && resources.swSweepPSO[18]) linear(resources.swSweepPSO[18], static_cast<UINT64>(youngMax) * youngRays);
                            GPU_TIMESTAMP_END(resources.blendStat->GetGPUQueryEndIndex());

                            GPU_TIMESTAMP_BEGIN(resources.relocateStat->GetGPUQueryBeginIndex());
                            UINT64 slots = 0;
                            for (UINT64 j = 0; j < srcNC; j++) slots += srcH(j);
                            if (lists)
                            {
                                // (the live probes listed, their dispatches sized, the sizes copied to the arguments buffer)
                                linear(resources.swSweepPSO[16], slots);
                                linear(resources.swSweepPSO[17], 64);
                                D3D12_RESOURCE_BARRIER t[2] = {};
                                t[0].Type = t[1].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                                t[0].Transition.pResource = d3dResources.swSrc; t[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                t[0].Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; t[0].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                t[1].Transition.pResource = d3dResources.swSrcArgs; t[1].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                                t[1].Transition.StateBefore = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT; t[1].Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
                                cmd->ResourceBarrier(2, t);
                                cmd->CopyBufferRegion(d3dResources.swSrcArgs, 0, d3dResources.swSrc, 128, 24 * srcNC);
                                std::swap(t[0].Transition.StateBefore, t[0].Transition.StateAfter);
                                std::swap(t[1].Transition.StateBefore, t[1].Transition.StateAfter);
                                cmd->ResourceBarrier(2, t);
                                for (UINT64 j = 0; j < srcNC && !(srcSkip & 2); j++) { setCascade(static_cast<int>(j)); indirect(resources.swSweepPSO[11], static_cast<UINT>(2 * j)); }
                                static const bool fuseLinks = !(getenv("RTXGI_SRC_FUSE_LINKS") && atoi(getenv("RTXGI_SRC_FUSE_LINKS")) == 0);
                                for (UINT64 j = 0; j + 1 < srcNC && !(srcSkip & 4) && !fuseLinks; j++) { setCascade(static_cast<int>(j)); indirect(resources.swSweepPSO[12], static_cast<UINT>(2 * j + 1)); }
                            }
                            else
                            {
                                if (!(srcSkip & 2)) linear(resources.swSweepPSO[11], srcNC * srcH0 * 32);
                                if (!(srcSkip & 4)) linear(resources.swSweepPSO[12], slots - srcH(srcNC - 1));
                            }
                            GPU_TIMESTAMP_END(resources.relocateStat->GetGPUQueryEndIndex());

                            GPU_TIMESTAMP_BEGIN(resources.classifyStat->GetGPUQueryBeginIndex());
                            for (int j = static_cast<int>(srcNC) - 1; j >= 0 && !(srcSkip & 4); j--)
                            {
                                setCascade(j);
                                if (lists) indirect(resources.swSweepPSO[13], static_cast<UINT>(2 * j));
                                else linear(resources.swSweepPSO[13], srcH0 * 32);
                            }
                            GPU_TIMESTAMP_END(resources.classifyStat->GetGPUQueryEndIndex());

                            GPU_TIMESTAMP_BEGIN(resources.variabilityStat->GetGPUQueryBeginIndex());
                            if (!(srcSkip & 8) && !shInMerge) linear(resources.swSweepPSO[14], srcH0 * 32);
                            GPU_TIMESTAMP_END(resources.variabilityStat->GetGPUQueryEndIndex());
                            if (d3dResources.swSrcReadback[d3d.frameIndex])
                            {
                                b.Transition.pResource = d3dResources.swSrc;
                                b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                                cmd->ResourceBarrier(1, &b);
                                cmd->CopyBufferRegion(d3dResources.swSrcReadback[d3d.frameIndex], 0, d3dResources.swSrc, 0, 64);
                                b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                                cmd->ResourceBarrier(1, &b);
                            }
                            // (the gather writes the indirect light; its first thread zeroes the counts for the next frame)
                            GPU_TIMESTAMP_BEGIN(resources.lightingStat->GetGPUQueryBeginIndex());

                            if (!(srcSkip & 16)) DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[15], d3d.width, d3d.height, 1, 8, 8, nodes);

                            GPU_TIMESTAMP_END(resources.lightingStat->GetGPUQueryEndIndex());
                            D3D12_RESOURCE_BARRIER uavOut = {};
                            uavOut.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            uavOut.UAV.pResource = resources.output;
                            cmd->ResourceBarrier(1, &uavOut);
                        }
                    }
                    static const bool ddgiSweep = getenv("RTXGI_SW_VOXEL_SWEEP") && atoi(getenv("RTXGI_SW_VOXEL_SWEEP")) != 0;  // (DDGI's own sweep: only asked for)
                    if (c0Mode == 0 && d3dResources.swSweepHits && !resources.srcActive && ddgiSweep)
                    {
                        b.Transition.pResource = d3dResources.swSweepHits;
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                        cmd->ResourceBarrier(1, &b);
                        cmd->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swSweepHits->GetGPUVirtualAddress());
                        DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[1], static_cast<UINT>(SWEEP_BYTES / 16), 1, 1, 64, 1, d3dResources.swClusterFlatNodesIndex);
                        D3D12_RESOURCE_BARRIER uavSweep = {};
                        uavSweep.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        uavSweep.UAV.pResource = d3dResources.swSweepHits;
                        cmd->ResourceBarrier(1, &uavSweep);
                        static const UINT sweepLevels = getenv("RTXGI_SW_SWEEP_LEVELS") ? static_cast<UINT>(atoi(getenv("RTXGI_SW_SWEEP_LEVELS"))) : 3u; // (timing only: fewer, the coarser levels' hits lost)
                        for (UINT v = 0; v < static_cast<UINT>(resources.selectedVolumes.size()); v++)
                        {
                            const DDGIVolume* sweepVolume = resources.selectedVolumes[v];
                            UINT w = 0, h = 0, dd = 0;
                            sweepVolume->GetRayDispatchDimensions(w, h, dd);
                            if (sweepVolume->GetIndex() >= 6 || w > 256 || h * dd > 2048) continue;
                            cmd->SetComputeRoot32BitConstants(1, DDGIRootConstants::GetNum32BitValues(), sweepVolume->GetRootConstants().GetData(), 0);
                            DispatchSoftwareRays(d3d, d3dResources, resources.swSweepPSO[0], w * sweepLevels * 256u, 1, 1, 256, 1, d3dResources.swClusterFlatNodesIndex);
                        }
                        b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                        cmd->ResourceBarrier(1, &b);
                    }
                }

                // Trace probe rays for each volume
                for(UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.selectedVolumes.size()); volumeIndex++)
                {
                    // Get the volume
                    const DDGIVolume* volume = resources.selectedVolumes[volumeIndex];

                    // Update the root constants
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(1, DDGIRootConstants::GetNum32BitValues(), volume->GetRootConstants().GetData(), 0);

                    // Get the ray dispatch dimensions
                    volume->GetRayDispatchDimensions(desc.Width, desc.Height, desc.Depth);

                    // Dispatch the rays (RTXGI_TRACE_REPEAT=<n>, measurement: n times (0: skipped), the trace's cost isolated by the difference)
                    static const int traceRepeat = std::getenv("RTXGI_TRACE_REPEAT") ? (std::max)(0, std::atoi(std::getenv("RTXGI_TRACE_REPEAT"))) : 1; // 0: no trace at all
                    for (int repeat = 0; repeat < (resources.srcActive ? 0 : traceRepeat); repeat++)
                    {
                    if (proxy && mergedVolumes)
                    {
                        if (volumeIndex == 0)
                        {
                            // dims.z is a volume's planes; the launch covers them all
                            const UINT consts[4] = { desc.Width, desc.Height, desc.Depth, d3dResources.swProxyNodesIndex };
                            d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(d3dResources.swRootParamIndex, 4, consts, 0);
                            d3d.cmdList[d3d.frameIndex]->SetPipelineState(resources.swProxyPSO);
                            d3d.cmdList[d3d.frameIndex]->Dispatch(DivRoundUp(desc.Width, SW_PROXY_PROBE_GROUP), desc.Height, desc.Depth * static_cast<UINT>(resources.selectedVolumes.size()));
                        }
                    }
                    else if (persistent)
                    {
                        // Enough waves to fill the GPU (each loops until the launch's rays are gone), at most one a wave of rays
                        const UINT slot = (volumeIndex * 8u + static_cast<UINT>(repeat)) % SW_PERSISTENT_SLOTS;
                        d3d.cmdList[d3d.frameIndex]->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swPersistentCounter->GetGPUVirtualAddress() + slot * 256ull);
                        const UINT consts[4] = { desc.Width, desc.Height, desc.Depth, d3dResources.swClusterFlatNodesIndex };
                        d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(d3dResources.swRootParamIndex, 4, consts, 0);
                        d3d.cmdList[d3d.frameIndex]->SetPipelineState(resources.swClusterFlatPSO);
                        d3d.cmdList[d3d.frameIndex]->Dispatch((std::min)(DivRoundUp(desc.Width * (volumeIndex < resources.probeListCount.size() && probeList ? (std::max)(resources.probeListCount[volumeIndex], 1u) : desc.Height * desc.Depth), 32u), 4096u), 1, 1);
                        if (SWSegments() && !SWLines() && resources.acRaysPerFrame && probeList && slot + 1u < SW_PERSISTENT_SLOTS)
                        {
                            // (RTXGI_SW_SEGMENTS: the rays' results from the segments, every segment written first)
                            D3D12_RESOURCE_BARRIER all = {};
                            all.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                            d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &all);
                            d3d.cmdList[d3d.frameIndex]->SetComputeRootUnorderedAccessView(d3dResources.swVoxelCacheParamIndex, d3dResources.swPersistentCounter->GetGPUVirtualAddress() + (slot + 1u) * 256ull);
                            d3d.cmdList[d3d.frameIndex]->Dispatch((std::min)(DivRoundUp(desc.Width * (std::max)(resources.probeListCount[volumeIndex], 1u), 32u), 4096u), 1, 1);
                        }
                    }
                    else if (clusters) DispatchSoftwareRays(d3d, d3dResources, resources.swClusterFlatPSO, desc.Width, desc.Height, desc.Depth, 32, 1, d3dResources.swClusterFlatNodesIndex);
                    else if (proxy) DispatchSoftwareRays(d3d, d3dResources, resources.swProxyPSO, desc.Width, desc.Height, desc.Depth, SW_PROXY_PROBE_GROUP, 1, d3dResources.swProxyNodesIndex);
                    else if (d3d.softwareRT) DispatchSoftwareRays(d3d, d3dResources, resources.swPSO, desc.Width, desc.Height, desc.Depth, 32, 1);
                    else d3d.cmdList[d3d.frameIndex]->DispatchRays(&desc);
                    }

                    // Transition the volume's irradiance, distance, and probe data texture arrays from read-only (non-pixel shader) to read-write (UAV)
                    volume->TransitionResources(d3d.cmdList[d3d.frameIndex], EDDGIExecutionStage::POST_PROBE_TRACE);

                    // Barrier(s)
                    barrier.UAV.pResource = volume->GetProbeRayData();
                    barriers.push_back(barrier);
                }

                // Wait for the ray traces to complete
                if (!barriers.empty())
                {
                    d3d.cmdList[d3d.frameIndex]->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
                }

                // RTXGI_SW_STATS: this frame's counters copied out, to be read when this frame slot comes round again
                if (rayStats)
                {
                    D3D12_RESOURCE_BARRIER b = {};
                    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    b.Transition.pResource = d3dResources.swRayStatsBuffer;
                    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                    b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                    d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &b);
                    d3d.cmdList[d3d.frameIndex]->CopyBufferRegion(d3dResources.swRayStatsReadback[d3d.frameIndex], 0, d3dResources.swRayStatsBuffer, 0, rayStatsBytes);
                    rayStatsCopySource = true;
                }

            #ifdef GFX_PERF_MARKERS
                PIXEndEvent(d3d.cmdList[d3d.frameIndex]);
            #endif
            }

            void GatherIndirectLighting(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
            {
            #ifdef GFX_PERF_MARKERS
                PIXBeginEvent(d3d.cmdList[d3d.frameIndex], PIX_COLOR(GFX_PERF_MARKER_GREEN), "Indirect Lighting");
            #endif

                // Transition the selected volume's irradiance, distance, and data texture arrays from read-write (UAV) to read-only (non-pixel shader)
                // Note: use PRE_GATHER_PS if using the pixel shader (instead of compute) to gather indirect light
                for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.selectedVolumes.size()); volumeIndex++)
                {
                    const DDGIVolume* volume = resources.selectedVolumes[volumeIndex];
                    volume->TransitionResources(d3d.cmdList[d3d.frameIndex], EDDGIExecutionStage::PRE_GATHER_CS);
                }

                // Set the descriptor heaps
                ID3D12DescriptorHeap* ppHeaps[] = { d3dResources.srvDescHeap, d3dResources.samplerDescHeap };
                d3d.cmdList[d3d.frameIndex]->SetDescriptorHeaps(_countof(ppHeaps), ppHeaps);

                // Set the root signature
                d3d.cmdList[d3d.frameIndex]->SetComputeRootSignature(d3dResources.rootSignature);

                // Set the root parameter descriptor tables
            #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
                d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(2, rtxgi::HeapStartGPU(d3dResources.samplerDescHeap));
                d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(3, rtxgi::HeapStartGPU(d3dResources.srvDescHeap));
            #endif

                // Set the PSO
                d3d.cmdList[d3d.frameIndex]->SetPipelineState(resources.indirectPSO);

                // Dispatch threads
                if (GatherBlock() && resources.indirectFillPSO[0])
                {
                    // (RTXGI_GATHER_BLOCK: a thread a block (g_gatherBlockSize a side), then a thread a pixel: IndirectCS.hlsl)
                    D3D12_RESOURCE_BARRIER uav = {};
                    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav.UAV.pResource = resources.output;
                    d3d.cmdList[d3d.frameIndex]->Dispatch(DivRoundUp(d3d.width, 8 * g_gatherBlockSize), DivRoundUp(d3d.height, 8 * g_gatherBlockSize), 1);  // (pass 1: 8 x 8 blocks a group, 2 x 2 too: a thread a block there)
                    d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                    d3d.cmdList[d3d.frameIndex]->SetPipelineState(resources.indirectFillPSO[0]);
                    d3d.cmdList[d3d.frameIndex]->Dispatch(DivRoundUp(d3d.width, 16), DivRoundUp(d3d.height, 16), 1);
                }
                else if (GatherSparse() && resources.indirectFillPSO[0] && resources.indirectFillPSO[1])
                {
                    // (RTXGI_GATHER_SPARSE: a thread a 2 x 2 block, three passes over the output: IndirectCS.hlsl)
                    const UINT gx = DivRoundUp(DivRoundUp(d3d.width, 2), 8), gy = DivRoundUp(DivRoundUp(d3d.height, 2), 4);
                    D3D12_RESOURCE_BARRIER uav = {};
                    uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                    uav.UAV.pResource = resources.output;
                    d3d.cmdList[d3d.frameIndex]->Dispatch(gx, gy, 1);
                    for (UINT pass = 0; pass < 2; pass++)
                    {
                        d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                        d3d.cmdList[d3d.frameIndex]->SetPipelineState(resources.indirectFillPSO[pass]);
                        d3d.cmdList[d3d.frameIndex]->Dispatch(gx, gy, 1);
                    }
                }
                else
                {
                    UINT groupsX = DivRoundUp(d3d.width, 8);
                    UINT groupsY = DivRoundUp(d3d.height, 4);
                    d3d.cmdList[d3d.frameIndex]->Dispatch(groupsX, groupsY, 1);
                }

                // Note: if using the pixel shader (instead of compute) to gather indirect light, transition
                // the selected volume's resources to D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
              //for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.selectedVolumes.size()); volumeIndex++)
              //{
              //    const DDGIVolume* volume = resources.selectedVolumes[volumeIndex];
              //    volume->TransitionResources(d3d.cmdList, EDDGIExecutionStage::POST_GATHER_PS);
              //}

                // Wait for the compute pass to finish
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barrier.UAV.pResource = resources.output;
                d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barrier);

            #ifdef GFX_PERF_MARKERS
                PIXEndEvent(d3d.cmdList[d3d.frameIndex]);
            #endif
            }

            //----------------------------------------------------------------------------------------------------------
            // Public Functions
            //----------------------------------------------------------------------------------------------------------

            /**
             * Create resources used by the DDGI passes.
             */
            bool Initialize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config, Instrumentation::Performance& perf, std::ofstream& log)
            {
                resources.log = &log;
                Graphics::DDGI::ProbeRayMode() = config.ddgi.acRayMode;  // (before any shader compiles: the volumes' and the trace's)
                // Validate the SDK version
                assert(RTXGI_VERSION::major == 1);
                assert(RTXGI_VERSION::minor == 3);
                assert(RTXGI_VERSION::revision == 7);
                assert(std::strcmp(RTXGI_VERSION::getVersionString(), "1.3.7") == 0);

                UINT numVolumes = static_cast<UINT>(config.ddgi.volumes.size());
                resources.cascades = (Configs::ActiveDDGICascades(config) > 0);
                g_gatherBlock = config.ddgi.gatherBlock;
                g_gatherBlockSize = GatherBlockSize(config);

                if (!CreateTextures(d3d, d3dResources, resources, log)) return false;
                resources.rpfChangeThreshold = (config.ddgi.acRaysPerFrame > 0 && !BlendIncremental()) ? config.ddgi.acRpfBlendThreshold : 0.f;
                if (!LoadAndCompileShaders(d3d, resources, numVolumes, log)) return false;
                if (!CreatePSOs(d3d, d3dResources, resources, log)) return false;
                if (!CreateShaderTable(d3d, d3dResources, resources, log)) return false;
                if (!UpdateShaderTable(d3d, d3dResources, resources, log)) return false;

                // Create the DDGIVolume resource indices structured buffer
                if (!CreateDDGIVolumeResourceIndicesBuffer(d3d, d3dResources, resources, numVolumes, log)) return false;

                // Create the DDGIVolume constants structured buffer
                if (!CreateDDGIVolumeConstantsBuffer(d3d, d3dResources, resources, numVolumes, log)) return false;

                // Create the RTV descriptor heap
                if (!CreateRTVDescriptorHeap(d3d, resources, numVolumes)) return false;

                // Initialize the DDGIVolumes
                for (UINT volumeIndex = 0; volumeIndex < numVolumes; volumeIndex++)
                {
                    Configs::DDGIVolume volumeConfig = config.ddgi.volumes[volumeIndex];
                    if (!CreateDDGIVolume(d3d, d3dResources, resources, volumeConfig, log)) return false;

                    // Clear the volume's probes at initialization
                    DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[volumeIndex]);
                    volume->ClearProbes(d3d.cmdList[d3d.frameIndex]);
                }

                // Setup performance stats
                perf.AddStat("DDGI", resources.cpuStat, resources.gpuStat);
                resources.rtStat = perf.AddGPUStat("  Probe Trace");
                resources.blendStat = perf.AddGPUStat("  Blend");
                resources.relocateStat = perf.AddGPUStat("  Relocate");
                resources.classifyStat = perf.AddGPUStat("  Classify");
                resources.lightingStat = perf.AddGPUStat("  Lighting");
                resources.variabilityStat = perf.AddGPUStat("  Variability");

                return true;
            }

            /**
             * Reload and compile shaders, recreate PSOs, and recreate the shader table.
             */
            bool Reload(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config, std::ofstream& log)
            {
                log << "Reloading DDGI shaders...";
                Graphics::DDGI::ProbeRayMode() = config.ddgi.acRayMode;
                // (the upscale switched: the output's rows for the blocks come or go)
                if (g_gatherBlock != config.ddgi.gatherBlock || g_gatherBlockSize != GatherBlockSize(config))
                {
                    g_gatherBlock = config.ddgi.gatherBlock;
                    g_gatherBlockSize = GatherBlockSize(config);
                    Graphics::WaitForGPU(d3d);
                    if (!CreateTextures(d3d, d3dResources, resources, log)) return false;
                }
                resources.rpfChangeThreshold = (config.ddgi.acRaysPerFrame > 0 && !BlendIncremental()) ? config.ddgi.acRpfBlendThreshold : 0.f;
                if (!LoadAndCompileShaders(d3d, resources, static_cast<UINT>(config.ddgi.volumes.size()), log)) return false;
                if (!CreatePSOs(d3d, d3dResources, resources, log)) return false;
                if (!UpdateShaderTable(d3d, d3dResources, resources, log)) return false;

                // Reinitialize the DDGIVolumes
                for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.volumes.size()); volumeIndex++)
                {
                    Configs::DDGIVolume volumeConfig = config.ddgi.volumes[volumeIndex];
                    if (!CreateDDGIVolume(d3d, d3dResources, resources, volumeConfig, log)) return false;
                }
                log << "done.\n";
                log << std::flush;

                return true;
            }

            /**
             * Resize screen-space buffers and update descriptors.
             */
            bool Resize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                if (!CreateTextures(d3d, d3dResources, resources, log)) return false;
                log << "DDGI resize, " << d3d.width << "x" << d3d.height << "\n";
                std::flush(log);
                return true;
            }

            /**
             * Update data before execute.
             */
            void Update(Globals& d3d, GlobalResources& d3dResources, Resources& resources, Configs::Config& config)
            {
                CPU_TIMESTAMP_BEGIN(resources.cpuStat);

                // (the GI method, from the UI: split radiance cascades in place of the volumes' update and gather)
                config.ddgi.srcAvailable = resources.srcAvailable;
                resources.srcRequested = config.ddgi.splitRC && resources.srcAvailable;
                resources.srcCatchUp = config.ddgi.srcCatchUp;

                resources.enabled = config.ddgi.enabled;
                if (resources.enabled)
                {
                    // Path Trace constants
                    d3dResources.constants.pt.rayNormalBias = config.pathTrace.rayNormalBias;
                    d3dResources.constants.pt.rayViewBias = config.pathTrace.rayViewBias;
                    d3dResources.constants.pt.samplesPerPixel = config.pathTrace.samplesPerPixel;
                    d3dResources.constants.pt.SetShaderExecutionReordering(config.ddgi.shaderExecutionReordering);

                    // Clear the selected volume, if necessary
                    if (config.ddgi.volumes[config.ddgi.selectedVolume].clearProbes)
                    {
                        DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[config.ddgi.selectedVolume]);
                        volume->ClearProbes(d3d.cmdList[d3d.frameIndex]);

                        config.ddgi.volumes[config.ddgi.selectedVolume].clearProbes = 0;
                        resources.numVolumeVariabilitySamples[config.ddgi.selectedVolume] = 0;
                    }

                    // The cluster LOD cut and the proxy's clipmap shells follow the cascades' centre (the camera)
                    resources.brixCenter = config.ddgi.cascadeAnchor;
                    d3d.cascadeAnchor[0] = config.ddgi.cascadeAnchor.x;
                    d3d.cascadeAnchor[1] = config.ddgi.cascadeAnchor.y;
                    d3d.cascadeAnchor[2] = config.ddgi.cascadeAnchor.z;

                    // Select the active volumes
                    resources.selectedVolumes.clear();
                    const UINT numCascades = Configs::ActiveDDGICascades(config);
                    for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.volumes.size()); volumeIndex++)
                    {
                        // TODO: processing to determine which volumes are in-frustum, active, and prioritized for update / render

                        // Get the volume
                        DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[volumeIndex]);

                        // Cascades follow the camera, and with time slicing update one a frame, in turn.
                        // A cascade that waits keeps its constants and textures as they were: it scrolls on its turn.
                        if (numCascades > 0)
                        {
                            const DirectX::XMFLOAT3& anchor = config.ddgi.cascadeAnchor;
                            // (not while a teleport's cut is being built: the probes stay at the old place, traced with its cut)
                            if (!d3dResources.swClusterJumpPending) volume->SetScrollAnchor({ anchor.x, anchor.y, anchor.z });
                            // (a teleport: all the way at once. Every probe is cleared and starts again, below.)
                            if (d3dResources.swClusterJumped) volume->SetProbeScrollSnap();
                            if (config.ddgi.cascadeTimeSliced && !config.ddgi.acProbeUpdates && (d3d.frameCounter % numCascades) != volumeIndex) continue;
                        }

                        // If the scene's lights, skylight, or geometry have changed *or* the volume moves *or* the probes are reset, reset the variability
                        if (config.ddgi.volumes[volumeIndex].clearProbeVariability) resources.numVolumeVariabilitySamples[volumeIndex] = 0;
                        // So does an object moving in the volume (the stock sample counted only lights, the sky and the
                        // volume itself: a converged volume stayed frozen while geometry moved through it)
                        {
                            const DDGIVolumeDesc& vd = volume->GetDesc();
                            const rtxgi::float3 o = volume->GetOrigin();
                            const bool turned = vd.movementType == EDDGIVolumeMovementType::Default && (vd.eulerAngles.x != 0.f || vd.eulerAngles.y != 0.f || vd.eulerAngles.z != 0.f);
                            // (a turned volume: its bounding sphere's box)
                            const float ex = 0.5f * vd.probeSpacing.x * (vd.probeCounts.x - 1), ey = 0.5f * vd.probeSpacing.y * (vd.probeCounts.y - 1), ez = 0.5f * vd.probeSpacing.z * (vd.probeCounts.z - 1);
                            const float r = sqrtf(ex * ex + ey * ey + ez * ez);
                            const float hx = turned ? r : ex, hy = turned ? r : ey, hz = turned ? r : ez;
                            for (const rtxgi::AABB& b : config.ddgi.movingBounds)
                            {
                                if (b.max.x < o.x - hx || b.min.x > o.x + hx || b.max.y < o.y - hy || b.min.y > o.y + hy || b.max.z < o.z - hz || b.min.z > o.z + hz) continue;
                                resources.numVolumeVariabilitySamples[volumeIndex] = 0;
                                break;
                            }
                        }

                        // Don't update volumes whose variability measurement is low enough to be considered converged
                        // Enforce a minimum of 16 samples to filter out early outliers
                        const uint32_t MinimumVariabilitySamples = 16;
                        float volumeAverageVariability = volume->GetVolumeAverageVariability();
                        // Cascades follow the camera: a scroll brings in probes to trace, relocate and classify, so they
                        // never stop for converging (a converged cascade would keep the probes that scrolled in as they came)
                        static const bool oldConverge = std::getenv("RTXGI_CASCADE_CONVERGE") != nullptr; // the old behaviour, for comparison
                        bool isConverged = !config.ddgi.acProbeUpdates && (numCascades == 0 || oldConverge) && volume->GetProbeVariabilityEnabled()
                                                && (resources.numVolumeVariabilitySamples[volumeIndex]++ > MinimumVariabilitySamples)
                                                && (volumeAverageVariability < config.ddgi.volumes[config.ddgi.selectedVolume].probeVariabilityThreshold);

                        // Add the volume to the list of volumes to update (it hasn't converged)
                        if (!isConverged) resources.selectedVolumes.push_back(volume);
                    }

                    // Update the constants for the selected DDGIVolumes
                    for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.selectedVolumes.size()); volumeIndex++)
                    {
                        resources.selectedVolumes[volumeIndex]->Update();
                    }

                    // Assassin's Creed style probe updates: every volume, this frame's probes chosen by priority
                    const bool acOn = config.ddgi.acProbeUpdates && resources.probeSchedules.size() >= resources.volumes.size()
                                      && resources.selectedVolumes.size() == resources.volumes.size();
                    resources.acActive = acOn;
                    resources.acRaysPerFrame = acOn ? config.ddgi.acRaysPerFrame : 0u;
                    for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.volumes.size()); volumeIndex++)
                    {
                        DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[volumeIndex]);
                        DDGIVolumeResourceIndices indices = volume->GetResourceIndices();
                        const UINT scheduleIndex = volumeIndex < resources.probeSchedules.size() ? resources.probeSchedules[volumeIndex].scheduleIndex : 0;
                        indices.probeScheduleUAVIndex = acOn ? scheduleIndex : 0xFFFFFFFF;
                        indices.probeScheduleSRVIndex = 0xFFFFFFFF;
                        indices.rayHitCacheUAVIndex = acOn ? scheduleIndex + 1 : 0xFFFFFFFF;
                        indices.rayHitCacheSRVIndex = 0xFFFFFFFF;
                        volume->SetResourceIndices(indices);
                        if (!acOn && volumeIndex < resources.probeSchedules.size()) resources.probeSchedules[volumeIndex].started = false;
                    }
                    // A teleport, or another world (GlobalResources::swClusterJumped): nothing the probes hold is of this
                    // place. The schedule starts again (every probe new: traced in full, no cached hits, its first
                    // trace replacing its history), and relocation and classification start from the grid. The
                    // probes' textures are cleared before this frame's rays (Execute).
                    if (d3dResources.swClusterJumped)
                    {
                        for (Resources::ProbeSchedule& ps : resources.probeSchedules) ps.started = false;
                        for (size_t v = 0; v < resources.volumes.size(); v++)
                        {
                            DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[v]);
                            if (volume->GetProbeRelocationEnabled()) volume->SetProbeRelocationNeedsReset(true);
                            if (volume->GetProbeClassificationEnabled()) volume->SetProbeClassificationNeedsReset(true);
                        }
                        resources.worldChanges++;
                    }
                    if (acOn) ScheduleProbes(d3d, resources, config);
                    // (rays per frame: k from the ray budget, ScheduleProbes)
                    if (acOn && config.ddgi.acRaysPerFrame > 0) resources.acRaysPerFrame = resources.acRpfK;
                    else { memset(resources.acCounts, 0, sizeof(resources.acCounts)); resources.acDynamic = 0; }
                    resources.frameBounds = config.ddgi.movingBounds;
                    static const char* insideEnv = getenv("RTXGI_PROBE_INSIDE");
                    resources.insideOn = insideEnv && atoi(insideEnv) != 0;

                }
                CPU_TIMESTAMP_END(resources.cpuStat);
            }

            /**
             * Record the graphics workload to the global command list.
             */
            /**
             * RTXGI_PROBE_INSIDE=1: counts the finest volume's probes (their relocated positions) inside a moving object.
             * Reads the slot's copy from MAX_FRAMES_IN_FLIGHT frames ago (its frame is done), then copies this frame's
             * probe data (after relocation and classification) into it, with the boxes and grid it was made with.
             */
            void ProbesInside(Globals& d3d, Resources& resources)
            {
                // RTXGI_PROBE_INSIDE_VOLUME=<n>: the volume (cascade) to watch, the finest by default
                static const char* insideVolumeEnv = getenv("RTXGI_PROBE_INSIDE_VOLUME");
                const size_t insideVolume = insideVolumeEnv ? (std::min)(static_cast<size_t>(atoi(insideVolumeEnv)), resources.volumes.size() - 1) : 0;
                DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[insideVolume]);
                ID3D12Resource* data = volume->GetProbeData();
                const D3D12_RESOURCE_DESC desc = data->GetDesc();
                if (desc.Format != DXGI_FORMAT_R16G16B16A16_FLOAT) return; // (the configs' format; others not read)
                Resources::InsideSlot& slot = resources.inside[d3d.frameIndex];

                if (slot.pending && slot.readback)
                {
                    void* mapped = nullptr;
                    if (SUCCEEDED(slot.readback->Map(0, nullptr, &mapped)))
                    {
                        const float s[3] = { slot.spacing.x, slot.spacing.y, slot.spacing.z };
                        const int n[3] = { slot.counts.x, slot.counts.y, slot.counts.z };
                        const int off[3] = { slot.offsets.x, slot.offsets.y, slot.offsets.z };
                        const float o[3] = { slot.origin.x, slot.origin.y, slot.origin.z };
                        UINT active = 0, inactive = 0;
                        const size_t numProbes = static_cast<size_t>(n[0]) * n[1] * n[2];
                        const bool compare = resources.insidePrevState.size() == numProbes && resources.insidePrevScroll.x == off[0]
                                             && resources.insidePrevScroll.y == off[1] && resources.insidePrevScroll.z == off[2];
                        resources.insidePrevOffset.resize(numProbes * 3);
                        resources.insidePrevDelta.resize(numProbes * 3);
                        resources.insidePrevState.resize(numProbes);
                        resources.insidePrevScroll = slot.offsets;
                        for (int sy = 0; sy < n[1]; sy++)
                        {
                            const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp = resources.insideFootprints[sy];
                            for (int sz = 0; sz < n[2]; sz++)
                            for (int sx = 0; sx < n[0]; sx++)
                            {
                                const uint16_t* t = reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(mapped) + fp.Offset + sz * fp.Footprint.RowPitch + sx * 8);
                                const int st[3] = { sx, sy, sz };
                                float p[3];
                                for (int a = 0; a < 3; a++)
                                {
                                    const int c = ((st[a] - off[a]) % n[a] + n[a]) % n[a]; // storage to grid coordinates
                                    p[a] = o[a] + (static_cast<float>(c) - 0.5f * (n[a] - 1)) * s[a] + DirectX::PackedVector::XMConvertHalfToFloat(t[a]) * s[a];
                                }
                                {
                                    const size_t q = (static_cast<size_t>(sy) * n[2] + sz) * n[0] + sx;
                                    const float state = DirectX::PackedVector::XMConvertHalfToFloat(t[3]);
                                    if (state > 0.75f) resources.allInactive++;
                                    // RTXGI_PROBE_DUMP=<read>: probes.txt, every probe at that read (storage x y z, position, offset, state)
                                    static const int dumpAt = getenv("RTXGI_PROBE_DUMP") ? atoi(getenv("RTXGI_PROBE_DUMP")) : -1;
                                    if (static_cast<int>(resources.insideFrames) == dumpAt)
                                    {
                                        static FILE* dump = fopen("probes.txt", "w");
                                        if (dump) fprintf(dump, "%d %d %d  %.3f %.3f %.3f  %.3f %.3f %.3f  %g\n", sx, sy, sz, p[0], p[1], p[2],
                                                          DirectX::PackedVector::XMConvertHalfToFloat(t[0]) * s[0], DirectX::PackedVector::XMConvertHalfToFloat(t[1]) * s[1],
                                                          DirectX::PackedVector::XMConvertHalfToFloat(t[2]) * s[2], state);
                                        if (dump) fflush(dump);
                                    }
                                    resources.allOffset += std::sqrt(double(DirectX::PackedVector::XMConvertHalfToFloat(t[0]) * s[0]) * (DirectX::PackedVector::XMConvertHalfToFloat(t[0]) * s[0]) + double(DirectX::PackedVector::XMConvertHalfToFloat(t[1]) * s[1]) * (DirectX::PackedVector::XMConvertHalfToFloat(t[1]) * s[1]) + double(DirectX::PackedVector::XMConvertHalfToFloat(t[2]) * s[2]) * (DirectX::PackedVector::XMConvertHalfToFloat(t[2]) * s[2]));
                                    float d[3], dd = 0.f, dot = 0.f, pd = 0.f;
                                    for (int a = 0; a < 3; a++)
                                    {
                                        const float offsetM = DirectX::PackedVector::XMConvertHalfToFloat(t[a]) * s[a];
                                        d[a] = offsetM - resources.insidePrevOffset[q * 3 + a];
                                        dd += d[a] * d[a];
                                        dot += d[a] * resources.insidePrevDelta[q * 3 + a];
                                        pd += resources.insidePrevDelta[q * 3 + a] * resources.insidePrevDelta[q * 3 + a];
                                        resources.insidePrevOffset[q * 3 + a] = offsetM;
                                    }
                                    if (compare)
                                    {
                                        const bool moved = dd > 0.02f * 0.02f;
                                        if (moved) resources.insideMoved++;
                                        if (moved && pd > 0.02f * 0.02f && dot < -0.5f * sqrtf(dd * pd)) resources.insideReversed++;
                                        if (state != resources.insidePrevState[q]) resources.insideFlipped++;
                                        // RTXGI_PROBE_INSIDE=2: every probe that moved or changed state, a line each
                                        // (probe-changes.txt: the read's number, grid coordinates, offset in meters,
                                        // state before and after)
                                        static FILE* changes = (getenv("RTXGI_PROBE_INSIDE") && atoi(getenv("RTXGI_PROBE_INSIDE")) == 2) ? fopen("probe-changes.txt", "w") : nullptr;
                                        if (changes && (moved || state != resources.insidePrevState[q]))
                                        {
                                            int g[3];
                                            for (int a = 0; a < 3; a++) g[a] = ((st[a] - off[a]) % n[a] + n[a]) % n[a];
                                            fprintf(changes, "%u %d %d %d  %.3f %.3f %.3f  %g -> %g\n", resources.insideFrames, g[0], g[1], g[2],
                                                    resources.insidePrevOffset[q * 3], resources.insidePrevOffset[q * 3 + 1], resources.insidePrevOffset[q * 3 + 2],
                                                    resources.insidePrevState[q], state);
                                            fflush(changes);
                                        }
                                    }
                                    for (int a = 0; a < 3; a++) resources.insidePrevDelta[q * 3 + a] = compare ? d[a] : 0.f;
                                    resources.insidePrevState[q] = state;
                                }
                                for (const rtxgi::AABB& b : slot.bounds)
                                {
                                    if (p[0] > b.min.x && p[0] < b.max.x && p[1] > b.min.y && p[1] < b.max.y && p[2] > b.min.z && p[2] < b.max.z)
                                    {
                                        if (DirectX::PackedVector::XMConvertHalfToFloat(t[3]) == 1.f) inactive++; else active++;
                                        break;
                                    }
                                }
                            }
                        }
                        const D3D12_RANGE none = { 0, 0 };
                        slot.readback->Unmap(0, &none);
                        resources.insideFrames++;
                        resources.insideActive += active;
                        resources.insideInactive += inactive;
                        resources.insideActiveMax = std::max(resources.insideActiveMax, active);
                    }
                    slot.pending = false;
                }

                // This frame's copy
                const UINT slices = desc.DepthOrArraySize;
                if (!slot.readback)
                {
                    resources.insideFootprints.resize(slices);
                    UINT64 bytes = 0;
                    d3d.device->GetCopyableFootprints(&desc, 0, slices, 0, resources.insideFootprints.data(), nullptr, nullptr, &bytes);
                    BufferDesc readback = { bytes, 0, EHeapType::READBACK, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE };
                    if (!CreateBuffer(d3d, readback, &slot.readback)) return;
                }
                ID3D12GraphicsCommandList* cmd = d3d.cmdList[d3d.frameIndex];
                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = data;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
                cmd->ResourceBarrier(1, &barrier);
                for (UINT i = 0; i < slices; i++)
                {
                    D3D12_TEXTURE_COPY_LOCATION dst = { slot.readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT };
                    dst.PlacedFootprint = resources.insideFootprints[i];
                    D3D12_TEXTURE_COPY_LOCATION src = { data, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
                    src.SubresourceIndex = i;
                    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                }
                std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
                cmd->ResourceBarrier(1, &barrier);
                slot.bounds = resources.frameBounds;
                slot.origin = volume->GetOrigin();
                slot.spacing = volume->GetDesc().probeSpacing;
                slot.counts = volume->GetProbeCounts();
                slot.offsets = volume->GetMovementType() != EDDGIVolumeMovementType::Default ? volume->GetScrollOffsets() : rtxgi::int3{ 0, 0, 0 };
                slot.pending = true;
            }

            void Execute(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
            {
            #ifdef GFX_PERF_MARKERS
                PIXBeginEvent(d3d.cmdList[d3d.frameIndex], PIX_COLOR(GFX_PERF_MARKER_GREEN), "RTXGI: DDGI");
            #endif
                CPU_TIMESTAMP_BEGIN(resources.cpuStat);
                GPU_TIMESTAMP_BEGIN(resources.gpuStat->GetGPUQueryBeginIndex());
                if (resources.enabled)
                {
                    UINT numVolumes = static_cast<UINT>(resources.selectedVolumes.size());

                    // Upload volume resource indices and constants
                    rtxgi::d3d12::UploadDDGIVolumeResourceIndices(d3d.cmdList[d3d.frameIndex], d3d.frameIndex, numVolumes, resources.selectedVolumes.data());
                    rtxgi::d3d12::UploadDDGIVolumeConstants(d3d.cmdList[d3d.frameIndex], d3d.frameIndex, numVolumes, resources.selectedVolumes.data());

                    // This frame's probe schedules (Assassin's Creed style probe updates)
                    CopyProbeSchedules(d3d, resources);

                    // After a teleport, or in another world, the probes hold another place's light: they start again,
                    // before this frame's rays. Relocation and classification too (Update asked for their resets): the
                    // rays leave from the grid's own points, and every probe traces all its rays.
                    if (d3dResources.swClusterJumped)
                    {
                        for (size_t v = 0; v < resources.volumes.size(); v++) static_cast<DDGIVolume*>(resources.volumes[v])->ClearProbes(d3d.cmdList[d3d.frameIndex]);
                        rtxgi::d3d12::RelocateDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data(), true);
                        rtxgi::d3d12::ClassifyDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data(), true);
                    }
                    d3dResources.swClusterJumped = false;

                    // Trace rays from DDGI probes to sample the environment
                    // (UAV barriers on every resource around it: the incremental blend's previous ray values, written by
                    // the trace and cleared by the last frame's blend)
                    {
                        D3D12_RESOURCE_BARRIER uav = {};
                        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                    }
                    GPU_TIMESTAMP_BEGIN(resources.rtStat->GetGPUQueryBeginIndex());
                    RayTraceVolumes(d3d, d3dResources, resources);
                    GPU_TIMESTAMP_END(resources.rtStat->GetGPUQueryEndIndex());
                    {
                        D3D12_RESOURCE_BARRIER uav = {};
                        uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                        d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &uav);
                    }

                    // Update volume probes
                    if (!resources.srcActive) { GPU_TIMESTAMP_BEGIN(resources.blendStat->GetGPUQueryBeginIndex()); }
                    if (!resources.srcActive) rtxgi::d3d12::UpdateDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    if (!resources.srcActive) { GPU_TIMESTAMP_END(resources.blendStat->GetGPUQueryEndIndex()); }

                    // Relocate probes if the feature is enabled
                    if (!resources.srcActive) { GPU_TIMESTAMP_BEGIN(resources.relocateStat->GetGPUQueryBeginIndex()); }
                    if (!resources.srcActive) rtxgi::d3d12::RelocateDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    if (!resources.srcActive) { GPU_TIMESTAMP_END(resources.relocateStat->GetGPUQueryEndIndex()); }

                    // Classify probes if the feature is enabled
                    if (!resources.srcActive) { GPU_TIMESTAMP_BEGIN(resources.classifyStat->GetGPUQueryBeginIndex()); }
                    if (!resources.srcActive) rtxgi::d3d12::ClassifyDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    if (!resources.srcActive) { GPU_TIMESTAMP_END(resources.classifyStat->GetGPUQueryEndIndex()); }

                    // Calculate variability
                    if (!resources.srcActive) { GPU_TIMESTAMP_BEGIN(resources.variabilityStat->GetGPUQueryBeginIndex()); }
                    if (!resources.srcActive) rtxgi::d3d12::CalculateDDGIVolumeVariability(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    // The readback happens immediately, not recorded on the command list, so will return a value from a previous update
                    rtxgi::d3d12::ReadbackDDGIVolumeVariability(numVolumes, resources.selectedVolumes.data());
                    if (!resources.srcActive) { GPU_TIMESTAMP_END(resources.variabilityStat->GetGPUQueryEndIndex()); }

                    // Gather indirect lighting in screen-space
                    if (!resources.srcActive) { GPU_TIMESTAMP_BEGIN(resources.lightingStat->GetGPUQueryBeginIndex()); }
                    if (!resources.srcActive) GatherIndirectLighting(d3d, d3dResources, resources);
                    if (!resources.srcActive) { GPU_TIMESTAMP_END(resources.lightingStat->GetGPUQueryEndIndex()); }

                    if (resources.insideOn && !resources.volumes.empty()) ProbesInside(d3d, resources);
                }
                GPU_TIMESTAMP_END(resources.gpuStat->GetGPUQueryEndIndex());
                CPU_TIMESTAMP_ENDANDRESOLVE(resources.cpuStat);

            #ifdef GFX_PERF_MARKERS
                PIXEndEvent(d3d.cmdList[d3d.frameIndex]);
            #endif
            }

            /**
             * Release resources.
             */
            void Cleanup(Resources& resources)
            {
                for (Resources::InsideSlot& slot : resources.inside) { SAFE_RELEASE(slot.readback); slot.pending = false; }
                SAFE_RELEASE(resources.output);

                SAFE_RELEASE(resources.shaderTable);
                SAFE_RELEASE(resources.shaderTableUpload);
                resources.rtShaders.Release();
                resources.indirectCS.Release();
                resources.indirectFillCS[0].Release(); resources.indirectFillCS[1].Release();

                SAFE_RELEASE(resources.swPSO);
                resources.swCS.Release();
                SAFE_RELEASE(resources.swClusterFlatPSO);
                resources.swClusterFlatCS.Release();
                for (int pass = 0; pass < 20; pass++) { SAFE_RELEASE(resources.swSweepPSO[pass]); resources.swSweepCS[pass].Release(); }
                SAFE_RELEASE(resources.swProxyPSO);
                resources.swProxyCS.Release();
                SAFE_RELEASE(resources.proxyBakePSO);
                resources.proxyBakeCS.Release();
                SAFE_RELEASE(resources.clusterBakePSO);
                resources.clusterBakeCS.Release();
                for (int pass = 0; pass < 3; pass++) { SAFE_RELEASE(resources.proxyWeldPSO[pass]); resources.proxyWeldCS[pass].Release(); }
                SAFE_RELEASE(resources.rtpso);
                SAFE_RELEASE(resources.rtpsoInfo);
                SAFE_RELEASE(resources.indirectPSO);
                SAFE_RELEASE(resources.indirectFillPSO[0]); SAFE_RELEASE(resources.indirectFillPSO[1]);

                resources.shaderTableSize = 0;
                resources.shaderTableRecordSize = 0;
                resources.shaderTableMissTableSize = 0;
                resources.shaderTableHitGroupTableSize = 0;

                resources.shaderTableRGSStartAddress = 0;
                resources.shaderTableMissTableStartAddress = 0;
                resources.shaderTableHitGroupTableStartAddress = 0;

                SAFE_RELEASE(resources.rtvDescriptorHeap);
                SAFE_RELEASE(resources.volumeResourceIndicesSTB);
                SAFE_RELEASE(resources.volumeResourceIndicesSTBUpload);

                resources.volumeResourceIndicesSTBSizeInBytes = 0;
                SAFE_RELEASE(resources.volumeConstantsSTB);
                SAFE_RELEASE(resources.volumeConstantsSTBUpload);
                resources.volumeConstantsSTBSizeInBytes = 0;

                // Release volumes
                for (size_t volumeIndex = 0; volumeIndex < resources.volumes.size(); volumeIndex++)
                {
                #if !RTXGI_DDGI_RESOURCE_MANAGEMENT
                    DestroyDDGIVolumeResources(resources, volumeIndex);
                #endif
                    SAFE_DELETE(resources.volumeDescs[volumeIndex].name);
                    resources.volumes[volumeIndex]->Destroy();
                    SAFE_DELETE(resources.volumes[volumeIndex]);
                }
                resources.volumeDescs.clear();
                resources.volumes.clear();
                resources.selectedVolumes.clear();
            }

            /**
             * Write the DDGI Volume texture resources to disk.
             * Note: not storing ray data or probe distance (for now) since WIC doesn't auto-convert 2 channel texture formats
             */
            bool WriteVolumesToDisk(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::string directory)
            {
                CoInitialize(NULL);
                bool success = true;
                for (UINT volumeIndex = 0; volumeIndex < static_cast<UINT>(resources.volumes.size()); volumeIndex++)
                {
                    // Get the volume
                    const DDGIVolume* volume = static_cast<DDGIVolume*>(resources.volumes[volumeIndex]);

                    // Start constructing the filename
                    std::string baseName = directory + "/DDGIVolume[" + volume->GetName() + "]";

                    // Write probe irradiance
                    std::string filename = baseName + "-Irradiance";
                    success &= WriteResourceToDisk(d3d, filename, volume->GetProbeIrradiance(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                    // Write probe data
                    if(volume->GetProbeRelocationEnabled() || volume->GetProbeClassificationEnabled())
                    {
                        filename = baseName + "-Probe-Data";
                        success &= WriteResourceToDisk(d3d, filename, volume->GetProbeData(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    }

                    // Write probe variability
                    if (volume->GetProbeVariabilityEnabled())
                    {
                        filename = baseName + "-Probe-Variability";
                        success &= WriteResourceToDisk(d3d, filename, volume->GetProbeVariability(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                        filename = baseName + "-Probe-Variability-Average";
                        success &= WriteResourceToDisk(d3d, filename, volume->GetProbeVariabilityAverage(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    }
                }
                return success;
            }

        } // namespace Graphics::D3D12::RTAO

    } // namespace Graphics::D3D12

    namespace DDGI
    {

        bool Initialize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config, Instrumentation::Performance& perf, std::ofstream& log)
        {
            return Graphics::D3D12::DDGI::Initialize(d3d, d3dResources, resources, config, perf, log);
        }

        bool Reload(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config, std::ofstream& log)
        {
            return Graphics::D3D12::DDGI::Reload(d3d, d3dResources, resources, config, log);
        }

        bool Resize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
        {
            return Graphics::D3D12::DDGI::Resize(d3d, d3dResources, resources, log);
        }

        void Update(Globals& d3d, GlobalResources& d3dResources, Resources& resources, Configs::Config& config)
        {
            return Graphics::D3D12::DDGI::Update(d3d, d3dResources, resources, config);
        }

        void Execute(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
        {
            return Graphics::D3D12::DDGI::Execute(d3d, d3dResources, resources);
        }

        void Cleanup(Globals& d3d, Resources& resources)
        {
            Graphics::D3D12::DDGI::Cleanup(resources);
        }

        bool WriteVolumesToDisk(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::string directory)
        {
            return Graphics::D3D12::DDGI::WriteVolumesToDisk(d3d, d3dResources, resources, directory);
        }

    } // namespace Graphics::DDGI
}
