/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#include "graphics/GBuffer.h"

namespace Graphics
{
    namespace D3D12
    {
        namespace GBuffer
        {

            //----------------------------------------------------------------------------------------------------------
            // Private Functions
            //----------------------------------------------------------------------------------------------------------

            bool LoadAndCompileShaders(Globals& d3d, Resources& resources, std::ofstream& log)
            {
                // Release existing shaders
                resources.shaders.Release();

                std::wstring root = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end());

                // Load and compile the ray generation shader
                resources.shaders.rgs.filepath = root + L"shaders/GBufferRGS.hlsl";
                resources.shaders.rgs.entryPoint = L"RayGen";
                resources.shaders.rgs.exportName = L"GBufferRGS";
                Shaders::AddDefine(resources.shaders.rgs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                Shaders::AddDefine(resources.shaders.rgs, L"GBUFFER_RASTER", L"1"); // primary visibility is rasterized
                CHECK(Shaders::Compile(d3d.shaderCompiler, resources.shaders.rgs), "compile GBuffer ray generation shader!\n", log);

                // Load and compile the miss shader
                resources.shaders.miss.filepath = root + L"shaders/Miss.hlsl";
                resources.shaders.miss.entryPoint = L"Miss";
                resources.shaders.miss.exportName = L"GBufferMiss";
                Shaders::AddDefine(resources.shaders.miss, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                CHECK(Shaders::Compile(d3d.shaderCompiler, resources.shaders.miss), "compile GBuffer miss shader!\n", log);

                // Add the hit group
                resources.shaders.hitGroups.emplace_back();

                Shaders::ShaderRTHitGroup& group = resources.shaders.hitGroups[0];
                group.exportName = L"GBufferHitGroup";

                // Load and compile the CHS
                group.chs.filepath = root + L"shaders/CHS.hlsl";
                group.chs.entryPoint = L"CHS_PRIMARY";
                group.chs.exportName = L"GBufferCHS";
                Shaders::AddDefine(group.chs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                CHECK(Shaders::Compile(d3d.shaderCompiler, group.chs), "compile GBuffer closest hit shader!\n", log);

                // Load and compile the AHS
                group.ahs.filepath = root + L"shaders/AHS.hlsl";
                group.ahs.entryPoint = L"AHS_PRIMARY";
                group.ahs.exportName = L"GBufferAHS";
                Shaders::AddDefine(group.ahs, L"RTXGI_BINDLESS_TYPE", std::to_wstring(RTXGI_BINDLESS_TYPE));
                CHECK(Shaders::Compile(d3d.shaderCompiler, group.ahs), "compile GBuffer any hit shader!\n", log);

                // Set the payload size
                resources.shaders.payloadSizeInBytes = sizeof(PackedPayload);

                return true;
            }

            /**
             * Software ray tracing's primary visibility: every triangle of its buffer rasterized into GBufferD
             * (triangle slot + 1), with a reversed depth buffer. The software G-buffer pass reads it per pixel.
             */
            static bool CompileRasterShader(Globals& d3d, Resources& resources, Shaders::ShaderProgram& sp, const wchar_t* entry, const wchar_t* profile)
            {
                sp.Release();
                std::wstring root = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end());
                sp.filepath = root + L"shaders/SoftwareRayGen.hlsl";
                sp.entryPoint = entry;
                sp.targetProfile = profile;
                for (const DxcDefine& define : resources.shaders.rgs.defines)
                {
                    if (std::wstring(define.Name) == L"HLSL") continue; // Shaders::Compile adds it
                    Shaders::AddDefine(sp, define.Name, define.Value ? define.Value : L"");
                }
                Shaders::AddDefine(sp, L"SW_RASTER", L"1");
                Shaders::AddDefine(sp, L"SW_RASTER_NEAR", L"0.01");
                Shaders::AddDefine(sp, L"SW_MISS", resources.shaders.miss.entryPoint);
                Shaders::AddDefine(sp, L"SW_CHS", resources.shaders.hitGroups[0].chs.entryPoint);
                Shaders::AddDefine(sp, L"SW_AHS", resources.shaders.hitGroups[0].ahs.entryPoint);
                return Shaders::Compile(d3d.shaderCompiler, sp, false);
            }

            static bool CreateRasterVisibilityPSO(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                SAFE_RELEASE(resources.rasterPSO);
                if (!CompileRasterShader(d3d, resources, resources.rasterVS, L"SWRasterVS", L"vs_6_6")) return false;
                if (!CompileRasterShader(d3d, resources, resources.rasterPS, L"SWRasterPS", L"ps_6_6")) return false;

                D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
                desc.pRootSignature = d3dResources.rootSignature;
                desc.VS = { resources.rasterVS.bytecode->GetBufferPointer(), resources.rasterVS.bytecode->GetBufferSize() };
                desc.PS = { resources.rasterPS.bytecode->GetBufferPointer(), resources.rasterPS.bytecode->GetBufferSize() };
                desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
                desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE; // every instance is TRIANGLE_CULL_DISABLE
                desc.RasterizerState.DepthClipEnable = TRUE;
                desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
                desc.DepthStencilState.DepthEnable = TRUE;
                desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
                desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER; // reversed depth
                desc.SampleMask = UINT_MAX;
                desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
                desc.NumRenderTargets = 1;
                desc.RTVFormats[0] = DXGI_FORMAT_R32G32B32A32_FLOAT;
                desc.DSVFormat = DXGI_FORMAT_D32_FLOAT;
                desc.SampleDesc.Count = 1;
                if (FAILED(d3d.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&resources.rasterPSO)))) return false;
            #ifdef GFX_NAME_OBJECTS
                resources.rasterPSO->SetName(L"GBuffer Visibility Raster PSO");
            #endif

                // Moving instances: the same state, their own shaders
                SAFE_RELEASE(resources.rasterInstancePSO);
                if (!CompileRasterShader(d3d, resources, resources.rasterInstanceVS, L"SWRasterInstanceVS", L"vs_6_6")) return false;
                if (!CompileRasterShader(d3d, resources, resources.rasterInstancePS, L"SWRasterInstancePS", L"ps_6_6")) return false;
                desc.VS = { resources.rasterInstanceVS.bytecode->GetBufferPointer(), resources.rasterInstanceVS.bytecode->GetBufferSize() };
                desc.PS = { resources.rasterInstancePS.bytecode->GetBufferPointer(), resources.rasterInstancePS.bytecode->GetBufferSize() };
                if (FAILED(d3d.device->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&resources.rasterInstancePSO)))) return false;
                return true;
            }

            // The depth buffer, and the views of it and of GBufferD; remade when the back buffer size changes
            static bool UpdateRasterTargets(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
            {
                if (resources.depth && resources.rasterTarget == d3dResources.rt.GBufferD
                    && resources.rasterWidth == static_cast<UINT>(d3d.width) && resources.rasterHeight == static_cast<UINT>(d3d.height)) return true;

                if (!resources.dsvHeap)
                {
                    D3D12_DESCRIPTOR_HEAP_DESC heap = { D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0 };
                    if (FAILED(d3d.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&resources.dsvHeap)))) return false;
                    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
                    if (FAILED(d3d.device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&resources.rtvHeap)))) return false;
                }

                SAFE_RELEASE(resources.depth);
                D3D12_RESOURCE_DESC desc = {};
                desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                desc.Width = static_cast<UINT64>(d3d.width);
                desc.Height = static_cast<UINT>(d3d.height);
                desc.DepthOrArraySize = 1;
                desc.MipLevels = 1;
                desc.Format = DXGI_FORMAT_D32_FLOAT;
                desc.SampleDesc.Count = 1;
                desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
                D3D12_CLEAR_VALUE clear = {};
                clear.Format = DXGI_FORMAT_D32_FLOAT;
                clear.DepthStencil.Depth = 0.f;
                D3D12_HEAP_PROPERTIES heapProps = {};
                heapProps.Type = D3D12_HEAP_TYPE_DEFAULT;
                if (FAILED(d3d.device->CreateCommittedResource(&heapProps, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_DEPTH_WRITE, &clear, IID_PPV_ARGS(&resources.depth)))) return false;
            #ifdef GFX_NAME_OBJECTS
                resources.depth->SetName(L"GBuffer Visibility Depth");
            #endif
                d3d.device->CreateDepthStencilView(resources.depth, nullptr, rtxgi::HeapStartCPU(resources.dsvHeap));
                d3d.device->CreateRenderTargetView(d3dResources.rt.GBufferD, nullptr, rtxgi::HeapStartCPU(resources.rtvHeap));

                resources.rasterTarget = d3dResources.rt.GBufferD;
                resources.rasterWidth = static_cast<UINT>(d3d.width);
                resources.rasterHeight = static_cast<UINT>(d3d.height);
                return true;
            }

            static void RasterizeVisibility(Globals& d3d, GlobalResources& d3dResources, Resources& resources, GlobalConstants& consts)
            {
                ID3D12GraphicsCommandList4* cmd = d3d.cmdList[d3d.frameIndex];
                if (!UpdateRasterTargets(d3d, d3dResources, resources)) return;

                D3D12_RESOURCE_BARRIER barrier = {};
                barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                barrier.Transition.pResource = d3dResources.rt.GBufferD;
                barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
                cmd->ResourceBarrier(1, &barrier);

                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtxgi::HeapStartCPU(resources.rtvHeap);
                const D3D12_CPU_DESCRIPTOR_HANDLE dsv = rtxgi::HeapStartCPU(resources.dsvHeap);
                const float clearColor[4] = { 0.f, 0.f, 0.f, 1.f };
                cmd->ClearRenderTargetView(rtv, clearColor, 0, nullptr);
                cmd->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.f, 0, 0, nullptr);
                cmd->OMSetRenderTargets(1, &rtv, FALSE, &dsv);

                const D3D12_VIEWPORT viewport = { 0.f, 0.f, static_cast<float>(d3d.width), static_cast<float>(d3d.height), 0.f, 1.f };
                const D3D12_RECT scissor = { 0, 0, d3d.width, d3d.height };
                cmd->RSSetViewports(1, &viewport);
                cmd->RSSetScissorRects(1, &scissor);

                cmd->SetGraphicsRootSignature(d3dResources.rootSignature);
                UINT offset = 0;
                cmd->SetGraphicsRoot32BitConstants(0, AppConsts::GetNum32BitValues(), consts.app.GetData(), offset);
                offset += AppConsts::GetAlignedNum32BitValues();
                cmd->SetGraphicsRoot32BitConstants(0, PathTraceConsts::GetNum32BitValues(), consts.pt.GetData(), offset);
                offset += PathTraceConsts::GetAlignedNum32BitValues();
                cmd->SetGraphicsRoot32BitConstants(0, LightingConsts::GetNum32BitValues(), consts.lights.GetData(), offset);
            #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
                cmd->SetGraphicsRootDescriptorTable(2, rtxgi::HeapStartGPU(d3dResources.samplerDescHeap));
                cmd->SetGraphicsRootDescriptorTable(3, rtxgi::HeapStartGPU(d3dResources.srvDescHeap));
            #endif
                const UINT swConsts[4] = { static_cast<UINT>(d3d.width), static_cast<UINT>(d3d.height), 1, d3dResources.swNodesIndex };
                cmd->SetGraphicsRoot32BitConstants(d3dResources.swRootParamIndex, 4, swConsts, 0);

                cmd->SetPipelineState(resources.rasterPSO);
                cmd->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                cmd->DrawInstanced(d3dResources.swNumTriSlots * 3, 1, 0, 0);

                // Moving instances, a draw per primitive with its instance's current transform
                if (resources.rasterInstancePSO && !d3dResources.swDynamicDraws.empty())
                {
                    cmd->SetPipelineState(resources.rasterInstancePSO);
                    for (const SWDynamicDraw& draw : d3dResources.swDynamicDraws)
                    {
                        const UINT instanceConsts[4] = { draw.instance, draw.geometry, 1, d3dResources.swNodesIndex };
                        cmd->SetGraphicsRoot32BitConstants(d3dResources.swRootParamIndex, 4, instanceConsts, 0);
                        cmd->DrawInstanced(draw.indexCount, 1, 0, 0);
                    }
                }

                barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
                barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                cmd->ResourceBarrier(1, &barrier);
            }

            bool CreatePSOs(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                // Release existing PSOs
                SAFE_RELEASE(resources.rtpsoInfo);
                SAFE_RELEASE(resources.rtpso);

                // Create the RTPSO
                CHECK(CreateRayTracingPSO(
                    d3d.device,
                    d3dResources.rootSignature,
                    resources.shaders,
                    &resources.rtpso,
                    &resources.rtpsoInfo),
                    "create GBuffer RTPSO!\n", log);

                // The same ray generation shader as a compute shader, for software ray tracing
                CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.shaders, 8, 8, resources.swCS, &resources.swPSO, { { L"SW_VISBUFFER", L"1" } }), "create GBuffer software ray tracing PSO!\n", log);
                CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.shaders.rgs, resources.shaders.rgs.filepath, resources.shaders.rgs.entryPoint,
                    L"SWProxyCHS", L"SWProxyDitherAHS", resources.shaders.miss.entryPoint, 8, 8, resources.swProxyCS, &resources.swProxyPSO,
                    { { L"SW_VISBUFFER", L"1" }, { L"SW_PROXY", L"1" }, { L"SW_PRIMARY_CHS", resources.shaders.hitGroups[0].chs.entryPoint } }), "create GBuffer proxy PSO!\n", log);
                CHECK(CreateRasterVisibilityPSO(d3d, d3dResources, resources, log), "create GBuffer visibility raster PSO!\n", log);

                // The ray tracing debug view: the TinyBVH with the probe rays' hit shaders, and the proxy
                {
                    const std::wstring file = std::wstring(d3d.shaderCompiler.root.begin(), d3d.shaderCompiler.root.end()) + L"shaders/DebugViewRGS.hlsl";
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.shaders.rgs, file, L"DebugView", L"CHS_GI", L"AHS_GI", resources.shaders.miss.entryPoint,
                        8, 8, resources.debugCS[0], &resources.debugPSO[0]), "create the ray tracing debug view PSO!\n", log);
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.shaders.rgs, file, L"DebugView", L"SWProxyCHS", L"SWProxyDitherAHS", resources.shaders.miss.entryPoint,
                        8, 8, resources.debugCS[1], &resources.debugPSO[1], { { L"SW_PROXY", L"1" } }), "create the ray tracing proxy debug view PSO!\n", log);
                    // The cluster LOD cut's one BVH (app.softwareClusters): its clusters' levels
                    CHECK(CreateSoftwareRayGenPSO(d3d, d3dResources, resources.shaders.rgs, file, L"DebugView", L"SWClusterCHS", L"SWClusterAHS", resources.shaders.miss.entryPoint,
                        8, 8, resources.debugCS[2], &resources.debugPSO[2],
                        { { L"SW_CLUSTER_FLAT", L"1" }, { L"SWK_STATS", L"1" }, { L"SW_CLUSTER_BAKED", d3d.clusterBaked ? L"1" : L"0" }, { L"SW_CLUSTER_ALPHA", std::to_wstring(d3d.clusterAlpha) }, { L"SW_VOXELS", d3d.softwareVoxels ? L"1" : L"0" }, { L"SW_VOXEL_OCC", getenv("RTXGI_SW_VOXEL_OCC") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_OCC"))) : std::wstring(L"0") }, { L"SW_VOXEL_SPLAT_EDGES", getenv("RTXGI_SW_VOXEL_EDGES") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_EDGES"))) : std::wstring(L"0") }, { L"SW_VOXEL_BRICK_GAUSS", getenv("RTXGI_SW_VOXEL_BGAUSS") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_BGAUSS"))) : std::wstring(L"0") }, { L"SW_VOXEL_BRICK_GAUSS_SUB", getenv("RTXGI_SW_VOXEL_BGAUSS_SUB") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_BGAUSS_SUB"))) : std::wstring(L"4") }, { L"SW_VOXEL_BRICK_GAUSS_MODE", getenv("RTXGI_SW_VOXEL_BGAUSS_MODE") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_BGAUSS_MODE"))) : std::wstring(L"1") }, { L"SW_VOXEL_SPLAT", getenv("RTXGI_SW_VOXEL_SPLAT") ? std::to_wstring(atoi(getenv("RTXGI_SW_VOXEL_SPLAT"))) : std::wstring(L"0") }, { L"SW_VOXEL_CELLS", (getenv("RTXGI_SW_VOXEL_CELLS") && atoi(getenv("RTXGI_SW_VOXEL_CELLS")) != 0) ? L"1" : L"0" }, { L"SW_VOXEL_PLANES", (getenv("RTXGI_SW_VOXEL_PLANES") && atof(getenv("RTXGI_SW_VOXEL_PLANES")) > 0.0) ? L"1" : L"0" }, { L"SW_VOXEL_PLANE_HALF", getenv("RTXGI_SW_VOXEL_PLANES") ? std::to_wstring(atof(getenv("RTXGI_SW_VOXEL_PLANES"))) + L"f" : std::wstring(L"0.25f") } }), "create the ray tracing cluster LOD single BVH debug view PSO!\n", log);
                }

            #ifdef GFX_NAME_OBJECTS
                resources.rtpso->SetName(L"GBuffer RTPSO");
            #endif

                return true;
            }

            bool CreateShaderTable(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                // The Shader Table layout is as follows:
                //    Entry 0:  Path Trace Ray Generation Shader
                //    Entry 1:  Path Trace Miss Shader
                //    Entry 2+: Path Trace HitGroups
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
                resources.shaderTableSize = (2 + static_cast<uint32_t>(resources.shaders.hitGroups.size())) * resources.shaderTableRecordSize;
                resources.shaderTableSize = ALIGN(D3D12_RAYTRACING_SHADER_TABLE_BYTE_ALIGNMENT, resources.shaderTableSize);

                // Create the shader table upload buffer resource
                BufferDesc desc = { resources.shaderTableSize, 0, EHeapType::UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.shaderTableUpload), "create GBuffer shader table upload buffer!", log);
            #ifdef GFX_NAME_OBJECTS
                resources.shaderTableUpload->SetName(L"GBuffer Shader Table Upload");
            #endif

                // Create the shader table buffer resource
                desc = { resources.shaderTableSize, 0, EHeapType::DEFAULT , D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_FLAG_NONE };
                CHECK(CreateBuffer(d3d, desc, &resources.shaderTable), "create GBuffer shader table!", log);
            #ifdef GFX_NAME_OBJECTS
                resources.shaderTable->SetName(L"GBuffer Shader Table");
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
                memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.shaders.rgs.exportName.c_str()), shaderIdSize);
                *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize) = rtxgi::HeapStartGPU(d3dResources.srvDescHeap);
                resources.shaderTableRGSStartAddress = resources.shaderTable->GetGPUVirtualAddress();

                // Entry 1: Miss Shader
                pData += resources.shaderTableRecordSize;
                memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.shaders.miss.exportName.c_str()), shaderIdSize);
                resources.shaderTableMissTableStartAddress = resources.shaderTableRGSStartAddress + resources.shaderTableRecordSize;
                resources.shaderTableMissTableSize = resources.shaderTableRecordSize;

                // Entries 2+: Hit Groups and descriptor heap pointers
                for (uint32_t hitGroupIndex = 0; hitGroupIndex < static_cast<uint32_t>(resources.shaders.hitGroups.size()); hitGroupIndex++)
                {
                    pData += resources.shaderTableRecordSize;
                    memcpy(pData, resources.rtpsoInfo->GetShaderIdentifier(resources.shaders.hitGroups[hitGroupIndex].exportName), shaderIdSize);
                    *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize) = rtxgi::HeapStartGPU(d3dResources.srvDescHeap);
                    *reinterpret_cast<D3D12_GPU_DESCRIPTOR_HANDLE*>(pData + shaderIdSize + 8) = rtxgi::HeapStartGPU(d3dResources.samplerDescHeap);
                }
                resources.shaderTableHitGroupTableStartAddress = resources.shaderTableMissTableStartAddress + resources.shaderTableMissTableSize;
                resources.shaderTableHitGroupTableSize = static_cast<uint32_t>(resources.shaders.hitGroups.size()) * resources.shaderTableRecordSize;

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

            //----------------------------------------------------------------------------------------------------------
            // Public Functions
            //----------------------------------------------------------------------------------------------------------

            /**
             * Create resources, shaders, and PSOs.
             */
            bool Initialize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, Instrumentation::Performance& perf, std::ofstream& log)
            {
                if(!LoadAndCompileShaders(d3d, resources, log)) return false;
                if(!CreatePSOs(d3d, d3dResources, resources, log)) return false;
                if(!CreateShaderTable(d3d, d3dResources, resources, log)) return false;
                if(!UpdateShaderTable(d3d, d3dResources, resources, log)) return false;

                perf.AddStat("GBuffer", resources.cpuStat, resources.gpuStat);

                return true;
            }

            /**
             * Reload and compile shaders, recreate PSOs, and recreate the shader table.
             */
            bool Reload(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
            {
                log << "Reloading GBuffer shaders...";
                if (!LoadAndCompileShaders(d3d, resources, log)) return false;
                if (!CreatePSOs(d3d, d3dResources, resources, log)) return false;
                if (!UpdateShaderTable(d3d, d3dResources, resources, log)) return false;
                log << "done.\n";
                log << std::flush;

                return true;
            }

            /**
             * Update data before execute.
             */
            void Update(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config)
            {
                CPU_TIMESTAMP_BEGIN(resources.cpuStat);

                // Update bias constants
                d3dResources.constants.pt.rayNormalBias = config.pathTrace.rayNormalBias;
                d3dResources.constants.pt.rayViewBias = config.pathTrace.rayViewBias;

                CPU_TIMESTAMP_END(resources.cpuStat);
            }

            /**
             * Record the workload to the global command list.
             */
            void Execute(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
            {
            #ifdef GFX_PERF_MARKERS
                PIXBeginEvent(d3d.cmdList[d3d.frameIndex], PIX_COLOR(GFX_PERF_MARKER_ORANGE), "GBuffer");
            #endif
                CPU_TIMESTAMP_BEGIN(resources.cpuStat);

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

                // Dispatch rays
                D3D12_DISPATCH_RAYS_DESC desc = {};
                desc.RayGenerationShaderRecord.StartAddress = resources.shaderTableRGSStartAddress;
                desc.RayGenerationShaderRecord.SizeInBytes = resources.shaderTableRecordSize;

                desc.MissShaderTable.StartAddress = resources.shaderTableMissTableStartAddress;
                desc.MissShaderTable.SizeInBytes = resources.shaderTableMissTableSize;
                desc.MissShaderTable.StrideInBytes = resources.shaderTableRecordSize;

                desc.HitGroupTable.StartAddress = resources.shaderTableHitGroupTableStartAddress;
                desc.HitGroupTable.SizeInBytes = resources.shaderTableHitGroupTableSize;
                desc.HitGroupTable.StrideInBytes = resources.shaderTableRecordSize;

                desc.Width = d3d.width;
                desc.Height = d3d.height;
                desc.Depth = 1;

                // Dispatch rays
                GPU_TIMESTAMP_BEGIN(resources.gpuStat->GetGPUQueryBeginIndex());
                // Primary visibility, rasterized for both the hardware and the software ray tracing paths
                {
                    RasterizeVisibility(d3d, d3dResources, resources, consts);
                    // Back to the compute root signature and tables the raster pass replaced
                    d3d.cmdList[d3d.frameIndex]->SetComputeRootSignature(d3dResources.rootSignature);
                    UINT o = 0;
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, AppConsts::GetNum32BitValues(), consts.app.GetData(), o);
                    o += AppConsts::GetAlignedNum32BitValues();
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, PathTraceConsts::GetNum32BitValues(), consts.pt.GetData(), o);
                    o += PathTraceConsts::GetAlignedNum32BitValues();
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(0, LightingConsts::GetNum32BitValues(), consts.lights.GetData(), o);
                #if RTXGI_BINDLESS_TYPE == RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS
                    d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(2, rtxgi::HeapStartGPU(d3dResources.samplerDescHeap));
                    d3d.cmdList[d3d.frameIndex]->SetComputeRootDescriptorTable(3, rtxgi::HeapStartGPU(d3dResources.srvDescHeap));
                #endif
                    // The triangle buffer's index, for GBufferRGS's hardware path (the software path sets its own)
                    const UINT swConsts[4] = { static_cast<UINT>(d3d.width), static_cast<UINT>(d3d.height), 1, d3dResources.swNodesIndex };
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(d3dResources.swRootParamIndex, 4, swConsts, 0);
                }
                // Set the PSO (after the raster pass, which binds its own)
                if (!d3d.softwareRT) d3d.cmdList[d3d.frameIndex]->SetPipelineState1(resources.rtpso);
                // Shadow rays trace the simplified proxy when it is on and built
                // (not the cluster LOD cut: measured 2.7 ms slower, and its coarse levels show in primary shadows)
                if (d3d.softwareRT && d3d.softwareProxy && d3dResources.swProxyState == 2)
                    DispatchSoftwareRays(d3d, d3dResources, resources.swProxyPSO, desc.Width, desc.Height, desc.Depth, 8, 8, d3dResources.swProxyNodesIndex);
                else if (d3d.softwareRT) DispatchSoftwareRays(d3d, d3dResources, resources.swPSO, desc.Width, desc.Height, desc.Depth, 8, 8);
                else d3d.cmdList[d3d.frameIndex]->DispatchRays(&desc);
                GPU_TIMESTAMP_END(resources.gpuStat->GetGPUQueryEndIndex());

                D3D12_RESOURCE_BARRIER barriers[4] = {};
                barriers[0].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[0].UAV.pResource = d3dResources.rt.GBufferA;
                barriers[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[1].UAV.pResource = d3dResources.rt.GBufferB;
                barriers[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[2].UAV.pResource = d3dResources.rt.GBufferC;
                barriers[3].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                barriers[3].UAV.pResource = d3dResources.rt.GBufferD;

                // Wait for the ray trace to complete
                d3d.cmdList[d3d.frameIndex]->ResourceBarrier(4, barriers);

                // Ray tracing debug view: camera rays through the scene the probe rays trace now, unlit, in place of the
                // G-buffer's albedo. 1: albedo, 2: a colour per triangle, 3: sun shadow, 4/5: the cluster LOD cut's
                // levels/clusters
                const int view = d3d.rtDebugView;
                if (d3d.softwareRT && view > 0)
                {
                    // The cluster LOD cut once its BVH is live; until then the proxy, or the full TinyBVH
                    const bool clusters = d3d.softwareClusters && d3dResources.swClusterFlatLive && resources.debugPSO[2];
                    const bool proxy = !clusters && d3d.softwareProxy && d3dResources.swProxyState == 2;
                    // Shader modes (DebugViewRGS.hlsl): 1 albedo, 2 triangles, 5 sun shadow, 7/8 cluster levels/clusters
                    UINT mode = (view == 2) ? 2u : (view == 3) ? 5u : 1u;
                    if (clusters && view == 4) mode = 7u;
                    if (clusters && view == 5) mode = 8u;
                    if (clusters && view == 6) mode = 9u;
                    if (view == 7) mode = 10u;  // (the voxel hit's neighbours' AO, red where its sun micro shadow closes)
                    UINT nodes = d3dResources.swNodesIndex;
                    ID3D12PipelineState* pso = resources.debugPSO[0];
                    if (clusters) { pso = resources.debugPSO[2]; nodes = d3dResources.swClusterFlatNodesIndex; }
                    else if (proxy) { pso = resources.debugPSO[1]; nodes = d3dResources.swProxyNodesIndex; }
                    const UINT swConsts[4] = { static_cast<UINT>(d3d.width), static_cast<UINT>(d3d.height), mode, nodes };
                    d3d.cmdList[d3d.frameIndex]->SetComputeRoot32BitConstants(d3dResources.swRootParamIndex, 4, swConsts, 0);
                    d3d.cmdList[d3d.frameIndex]->SetPipelineState(pso);
                    d3d.cmdList[d3d.frameIndex]->Dispatch(DivRoundUp(d3d.width, 8), DivRoundUp(d3d.height, 8), 1);
                    d3d.cmdList[d3d.frameIndex]->ResourceBarrier(1, &barriers[0]);
                }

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
                // Release shaders and shader table
                resources.shaders.Release();
                SAFE_RELEASE(resources.shaderTable);
                SAFE_RELEASE(resources.shaderTableUpload);

                // Release PSOs
                SAFE_RELEASE(resources.rtpsoInfo);
                SAFE_RELEASE(resources.swPSO);
                resources.swCS.Release();
                SAFE_RELEASE(resources.rtpso);
                for (int i = 0; i < 3; i++) { SAFE_RELEASE(resources.debugPSO[i]); resources.debugCS[i].Release(); }
                SAFE_RELEASE(resources.swProxyPSO);
                resources.swProxyCS.Release();

                // Release the visibility raster pass
                SAFE_RELEASE(resources.rasterPSO);
                resources.rasterVS.Release();
                resources.rasterPS.Release();
                SAFE_RELEASE(resources.rasterInstancePSO);
                resources.rasterInstanceVS.Release();
                resources.rasterInstancePS.Release();
                SAFE_RELEASE(resources.depth);
                SAFE_RELEASE(resources.dsvHeap);
                SAFE_RELEASE(resources.rtvHeap);
                resources.rasterTarget = nullptr;
            }

            /**
             * Write the GBuffer texture resources to disk.
             */
            bool WriteGBufferToDisk(Globals& d3d, GlobalResources& d3dResources, std::string directory)
            {
                CoInitialize(NULL);
                bool success = WriteResourceToDisk(d3d, directory + "/R-GBufferA", d3dResources.rt.GBufferA, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                success &= WriteResourceToDisk(d3d, directory + "/R-GBufferB", d3dResources.rt.GBufferB, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                success &= WriteResourceToDisk(d3d, directory + "/R-GBufferC", d3dResources.rt.GBufferC, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                success &= WriteResourceToDisk(d3d, directory + "/R-GBufferD", d3dResources.rt.GBufferD, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                return success;
            }

        } // namespace Graphics::D3D12::GBuffer

    } // namespace Graphics::D3D12

    namespace GBuffer
    {

        bool Initialize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, Instrumentation::Performance& perf, std::ofstream& log)
        {
            return Graphics::D3D12::GBuffer::Initialize(d3d, d3dResources, resources, perf, log);
        }

        bool Reload(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
        {
            return Graphics::D3D12::GBuffer::Reload(d3d, d3dResources, resources, log);
        }

        bool Resize(Globals& d3d, GlobalResources& d3dResources, Resources& resources, std::ofstream& log)
        {
            return true; // nothing to do here in D3D12
        }

        void Update(Globals& d3d, GlobalResources& d3dResources, Resources& resources, const Configs::Config& config)
        {
            return Graphics::D3D12::GBuffer::Update(d3d, d3dResources, resources, config);
        }

        void Execute(Globals& d3d, GlobalResources& d3dResources, Resources& resources)
        {
            return Graphics::D3D12::GBuffer::Execute(d3d, d3dResources, resources);
        }

        bool WriteGBufferToDisk(Globals& d3d, GlobalResources& d3dResources, std::string directory)
        {
            return Graphics::D3D12::GBuffer::WriteGBufferToDisk(d3d, d3dResources, directory);
        }

        void Cleanup(Globals& d3d, Resources& resources)
        {
            Graphics::D3D12::GBuffer::Cleanup(resources);
        }

    } // namespace Graphics::GBuffer
}
