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
            enum EProbeSchedule : uint8_t { PROBE_SKIP = 0, PROBE_TRACE = 1, PROBE_RELIGHT = 2, PROBE_NEW = 3 };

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

                const size_t numProbes = static_cast<size_t>(volumeDesc.probeCounts.x) * volumeDesc.probeCounts.y * volumeDesc.probeCounts.z;
                ps.generation.assign(numProbes, 0);
                ps.cached.assign(numProbes, 0);
                ps.pending.assign(numProbes, 0);
                ps.mode.assign(numProbes, PROBE_SKIP);
                ps.lastUpdate.assign(numProbes, 0);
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
                ps = Resources::ProbeSchedule();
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

                // 1) New probes: every one, whatever the budget (fresh probes are rebuilt in full). Each is visited once a
                // frame: those with traces left go to the back of the queue, for the next frame.
                for (UINT oi = 0; oi < numVolumes; oi++)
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

                // 2) Traced (the probes' hits as they are now), round robin; 3) lit again, round robin
                const UINT rest = budget > counts[0] ? budget - counts[0] : 0;
                const UINT traceBudget = static_cast<UINT>(rest * std::clamp(config.ddgi.acTraceShare, 0.f, 1.f) + 0.5f);
                for (int pass = 0; pass < 2; pass++)
                {
                    const UINT passBudget = pass == 0 ? traceBudget : rest - counts[1];
                    uint64_t& cursor = pass == 0 ? resources.acTraceCursor : resources.acRelightCursor;
                    UINT& count = counts[1 + pass];
                    for (uint64_t visited = 0; visited < totalProbes && count < passBudget; visited++)
                    {
                        // The cursor's probe, counting the volumes biggest first
                        uint64_t c = cursor++ % totalProbes;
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
                volumeDesc.probeBlendingUnbiased = config.unbiasedBlend;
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
                TextureDesc desc = { static_cast<uint32_t>(d3d.width), static_cast<uint32_t>(d3d.height), 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS };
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
                    resources.indirectCS.filepath = shaderPath.c_str();
                    resources.indirectCS.entryPoint = L"CS";
                    resources.indirectCS.targetProfile = L"cs_6_6";

                    Shaders::AddDefine(resources.indirectCS, L"CONSTS_REGISTER", L"b0");   // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                    Shaders::AddDefine(resources.indirectCS, L"CONSTS_SPACE", L"space1");  // for DDGIRootConstants, see Direct3D12.cpp::CreateGlobalRootSignature(...)
                    Shaders::AddDefine(resources.indirectCS, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                    Shaders::AddDefine(resources.indirectCS, L"RTXGI_COORDINATE_SYSTEM", std::to_wstring(RTXGI_COORDINATE_SYSTEM));
                    Shaders::AddDefine(resources.indirectCS, L"RTXGI_DDGI_NUM_VOLUMES", std::to_wstring(numVolumes));
                    Shaders::AddDefine(resources.indirectCS, L"DDGI_CASCADES", resources.cascades ? L"1" : L"0");
                    Shaders::AddDefine(resources.indirectCS, L"THGP_DIM_X", L"8");
                    Shaders::AddDefine(resources.indirectCS, L"THGP_DIM_Y", L"4");
                    CHECK(Shaders::Compile(d3d.shaderCompiler, resources.indirectCS), "compile indirect lighting compute shader!\n", log);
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
                    blend.insert(blend.end(), { { L"RTXGI_DDGI_BLEND_RAYS_PER_PROBE", L"256" }, { L"RTXGI_DDGI_BLEND_SHARED_MEMORY", L"1" }, { L"RTXGI_DDGI_BLEND_SCROLL_SHARED_MEMORY", L"0" }, { L"RTXGI_DDGI_BLEND_UNBIASED", L"1" } });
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
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.rtShaders.rgs, resources.rtShaders.rgs.filepath, resources.rtShaders.rgs.entryPoint,
                        L"SWClusterCHS", L"SWClusterAHS", resources.rtShaders.miss.entryPoint, 32, 1, resources.swClusterFlatCS, &resources.swClusterFlatPSO,
                        { { L"SW_PROFILE", profile }, { L"RTXGI_DDGI_SM50", d3d.dx11Compatible ? L"1" : L"0" }, { L"SW_CLUSTER_FLAT", L"1" }, { L"SW_DX11", d3d.dx11Compatible ? L"1" : L"0" }, { L"SW_CLUSTER_BAKED", d3d.clusterBaked ? L"1" : L"0" }, { L"SW_CLUSTER_ALPHA", std::to_wstring(d3d.clusterAlpha) } }),
                        "create DDGI cluster LOD single BVH probe trace PSO!\n", log);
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
                    for (int repeat = 0; repeat < traceRepeat; repeat++)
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
                UINT groupsX = DivRoundUp(d3d.width, 8);
                UINT groupsY = DivRoundUp(d3d.height, 4);
                d3d.cmdList[d3d.frameIndex]->Dispatch(groupsX, groupsY, 1);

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
                // Validate the SDK version
                assert(RTXGI_VERSION::major == 1);
                assert(RTXGI_VERSION::minor == 3);
                assert(RTXGI_VERSION::revision == 7);
                assert(std::strcmp(RTXGI_VERSION::getVersionString(), "1.3.7") == 0);

                UINT numVolumes = static_cast<UINT>(config.ddgi.volumes.size());
                resources.cascades = (Configs::ActiveDDGICascades(config) > 0);

                if (!CreateTextures(d3d, d3dResources, resources, log)) return false;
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
                            volume->SetScrollAnchor({ anchor.x, anchor.y, anchor.z });
                            // (a teleport: all the way at once. Every probe is cleared and starts again, below.)
                            if (d3dResources.swClusterJumped) volume->SetProbeScrollSnap();
                            if (config.ddgi.cascadeTimeSliced && !config.ddgi.acProbeUpdates && (d3d.frameCounter % numCascades) != volumeIndex) continue;
                        }

                        // If the scene's lights, skylight, or geometry have changed *or* the volume moves *or* the probes are reset, reset the variability
                        if (config.ddgi.volumes[volumeIndex].clearProbeVariability) resources.numVolumeVariabilitySamples[volumeIndex] = 0;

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
                    else memset(resources.acCounts, 0, sizeof(resources.acCounts));

                }
                CPU_TIMESTAMP_END(resources.cpuStat);
            }

            /**
             * Record the graphics workload to the global command list.
             */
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
                    GPU_TIMESTAMP_BEGIN(resources.rtStat->GetGPUQueryBeginIndex());
                    RayTraceVolumes(d3d, d3dResources, resources);
                    GPU_TIMESTAMP_END(resources.rtStat->GetGPUQueryEndIndex());

                    // Update volume probes
                    GPU_TIMESTAMP_BEGIN(resources.blendStat->GetGPUQueryBeginIndex());
                    rtxgi::d3d12::UpdateDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    GPU_TIMESTAMP_END(resources.blendStat->GetGPUQueryEndIndex());

                    // Relocate probes if the feature is enabled
                    GPU_TIMESTAMP_BEGIN(resources.relocateStat->GetGPUQueryBeginIndex());
                    rtxgi::d3d12::RelocateDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    GPU_TIMESTAMP_END(resources.relocateStat->GetGPUQueryEndIndex());

                    // Classify probes if the feature is enabled
                    GPU_TIMESTAMP_BEGIN(resources.classifyStat->GetGPUQueryBeginIndex());
                    rtxgi::d3d12::ClassifyDDGIVolumeProbes(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    GPU_TIMESTAMP_END(resources.classifyStat->GetGPUQueryEndIndex());

                    // Calculate variability
                    GPU_TIMESTAMP_BEGIN(resources.variabilityStat->GetGPUQueryBeginIndex());
                    rtxgi::d3d12::CalculateDDGIVolumeVariability(d3d.cmdList[d3d.frameIndex], numVolumes, resources.selectedVolumes.data());
                    // The readback happens immediately, not recorded on the command list, so will return a value from a previous update
                    rtxgi::d3d12::ReadbackDDGIVolumeVariability(numVolumes, resources.selectedVolumes.data());
                    GPU_TIMESTAMP_END(resources.variabilityStat->GetGPUQueryEndIndex());

                    // Gather indirect lighting in screen-space
                    GPU_TIMESTAMP_BEGIN(resources.lightingStat->GetGPUQueryBeginIndex());
                    GatherIndirectLighting(d3d, d3dResources, resources);
                    GPU_TIMESTAMP_END(resources.lightingStat->GetGPUQueryEndIndex());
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
                SAFE_RELEASE(resources.output);

                SAFE_RELEASE(resources.shaderTable);
                SAFE_RELEASE(resources.shaderTableUpload);
                resources.rtShaders.Release();
                resources.indirectCS.Release();

                SAFE_RELEASE(resources.swPSO);
                resources.swCS.Release();
                SAFE_RELEASE(resources.swClusterFlatPSO);
                resources.swClusterFlatCS.Release();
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
