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

namespace Graphics
{
    namespace D3D12
    {
        namespace GBuffer
        {
            struct Resources
            {
                ID3D12Resource*              shaderTable = nullptr;
                ID3D12Resource*              shaderTableUpload = nullptr;
                Shaders::ShaderRTPipeline    shaders;

                ID3D12StateObject*           rtpso = nullptr;

                Shaders::ShaderProgram       swCS;            // software ray tracing

                ID3D12PipelineState*         swPSO = nullptr;
                Shaders::ShaderProgram       swProxyCS;       // the same, with its rays tracing the simplified proxy
                ID3D12PipelineState*         swProxyPSO = nullptr;

                // Ray tracing debug view (DebugViewRGS.hlsl): through the TinyBVH, and through the proxy
                Shaders::ShaderProgram       debugCS[3];
                ID3D12PipelineState*         debugPSO[3] = {}; // TinyBVH, proxy BVH, cluster LOD single BVH

                // Software ray tracing: primary visibility is rasterized (see SWRasterVS/PS in SoftwareRayGen.hlsl)
                Shaders::ShaderProgram       rasterVS;
                Shaders::ShaderProgram       rasterPS;
                ID3D12PipelineState*         rasterPSO = nullptr;
                Shaders::ShaderProgram       rasterInstanceVS;          // moving instances, with their transforms
                Shaders::ShaderProgram       rasterInstancePS;
                ID3D12PipelineState*         rasterInstancePSO = nullptr;
                ID3D12Resource*              depth = nullptr;
                ID3D12DescriptorHeap*        dsvHeap = nullptr;
                ID3D12DescriptorHeap*        rtvHeap = nullptr;
                ID3D12Resource*              rasterTarget = nullptr;  // the GBufferD the RTV was made for
                UINT                         rasterWidth = 0;
                UINT                         rasterHeight = 0;
                ID3D12StateObjectProperties* rtpsoInfo = nullptr;

                uint32_t                     shaderTableSize = 0;
                uint32_t                     shaderTableRecordSize = 0;
                uint32_t                     shaderTableMissTableSize = 0;
                uint32_t                     shaderTableHitGroupTableSize = 0;

                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableRGSStartAddress = 0;
                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableMissTableStartAddress = 0;
                D3D12_GPU_VIRTUAL_ADDRESS    shaderTableHitGroupTableStartAddress = 0;

                Instrumentation::Stat*       cpuStat = nullptr;
                Instrumentation::Stat*       gpuStat = nullptr;
            };
        }
    }

    namespace GBuffer
    {
        using Resources = Graphics::D3D12::GBuffer::Resources;
    }
}


