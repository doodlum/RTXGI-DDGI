/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#ifndef RTXGI_DDGI_COMMON_HLSL
#define RTXGI_DDGI_COMMON_HLSL

// RTXGI_DDGI_SM50: the probe update shaders written to Shader Model 5.0 (Direct3D 11.0) rules:
//  - no load from a typed UAV of a multi-channel format: what a pass reads of the texture it writes comes from
//    a read only view (RTXGI_DDGI_SM50_FIXED: an SRV of a copy made before the pass; with bindless resources, on
//    Direct3D 12, the UAV itself, so that the same logic can run in the test harness);
//  - no write to part of a texel (it would be such a load): whole texels are written;
//  - no thread sync in varying flow control (FXC's X3663/X4026): no early return before a sync;
//  - RTXGI_DDGI_SM50_FIXED (SM50 with RTXGI_DDGI_BINDLESS_RESOURCES defined as 0): every resource at a fixed register, no register
//    spaces, no ConstantBuffer<>, no resource arrays.
#ifndef RTXGI_DDGI_SM50
#define RTXGI_DDGI_SM50 0
#endif
#if RTXGI_DDGI_SM50 && defined(RTXGI_DDGI_BINDLESS_RESOURCES) && !RTXGI_DDGI_BINDLESS_RESOURCES
#define RTXGI_DDGI_SM50_FIXED 1
#else
#define RTXGI_DDGI_SM50_FIXED 0
#endif
#ifndef RTXGI_DDGI_SM50_SCHEDULE
#define RTXGI_DDGI_SM50_SCHEDULE 0 // RTXGI_DDGI_SM50_FIXED: 1 binds the per-probe schedule texture
#endif
// A texture a pass only reads
#if RTXGI_DDGI_SM50_FIXED
#define RTXGI_DDGI_TEX_RO Texture2DArray<float4>
#else
#define RTXGI_DDGI_TEX_RO RWTexture2DArray<float4>
#endif

#include "../../Common.hlsl"
#include "../../Platform.hlsl"
#include "../../../include/rtxgi/Defines.h"
#include "../../../include/rtxgi/ddgi/DDGIRootConstants.h"
#include "../../../include/rtxgi/ddgi/DDGIVolumeDescGPU.h"

//------------------------------------------------------------------------
// Defines
//------------------------------------------------------------------------

// Bindless resource implementation type
#define RTXGI_BINDLESS_TYPE_RESOURCE_ARRAYS 0
#define RTXGI_BINDLESS_TYPE_DESCRIPTOR_HEAP 1

// Texture formats (matches EDDGIVolumeTextureFormat)
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_U32 0
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F16 1
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F16x2 2
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F16x4 3
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32 4
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x2 5
#define RTXGI_DDGI_VOLUME_TEXTURE_FORMAT_F32x4 6

// The number of fixed rays that are used by probe relocation and classification.
// These rays directions are always the same to produce temporally stable results.
#define RTXGI_DDGI_NUM_FIXED_RAYS 32

// Probe classification states
#define RTXGI_DDGI_PROBE_STATE_ACTIVE 0     // probe shoots rays and may be sampled by a front facing surface or another probe (recursive irradiance)
#define RTXGI_DDGI_PROBE_STATE_INACTIVE 1   // probe doesn't need to shoot rays, it isn't near a front facing surface
// Active, but not classified since it was reset or scrolled in (2026-12-20). It is active wherever a state is read (the
// checks compare with INACTIVE, or truncate to an int). Classification tells it from ACTIVE: a probe classified
// active, traced from outside, that then finds itself inside geometry was overrun by a moving object, and keeps its
// state; a new probe inside geometry goes inactive.
#define RTXGI_DDGI_PROBE_STATE_NEW 0.5f

// Volume movement types
#define RTXGI_DDGI_VOLUME_MOVEMENT_TYPE_DEFAULT 0
#define RTXGI_DDGI_VOLUME_MOVEMENT_TYPE_SCROLLING 1

//------------------------------------------------------------------------
// Helpers
//------------------------------------------------------------------------

bool IsVolumeMovementScrolling(DDGIVolumeDescGPU volume)
{
    return (volume.movementType == RTXGI_DDGI_VOLUME_MOVEMENT_TYPE_SCROLLING);
}

#endif // RTXGI_DDGI_COMMON_HLSL
