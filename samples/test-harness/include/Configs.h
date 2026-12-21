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

#include "Common.h"

#include <rtxgi/ddgi/DDGIVolume.h>
#include <fstream>

using namespace DirectX;

namespace Configs
{

    // --- DDGI Configuration -------------------------

    struct DDGIVolumeTextures
    {
        rtxgi::EDDGIVolumeTextureFormat rayDataFormat;
        rtxgi::EDDGIVolumeTextureFormat irradianceFormat;
        rtxgi::EDDGIVolumeTextureFormat distanceFormat;
        rtxgi::EDDGIVolumeTextureFormat dataFormat;
        rtxgi::EDDGIVolumeTextureFormat variabilityFormat;
    };

    struct DDGIVolume
    {
        std::string        name = "";
        uint32_t           index = 0;
        uint32_t           rngSeed = 0;

        bool               insertPerfMarkers = false;
        bool               showProbes = false;
        bool               clearProbes = false;
        bool               probeRelocationEnabled = false;
        bool               probeClassificationEnabled = false;
        bool               probeVariabilityEnabled = false;
        bool               infiniteScrollingEnabled = false;
        bool               clearProbeVariability = false;

        DirectX::XMFLOAT3  origin = { 0.f, 0.f, 0.f };
        DirectX::XMFLOAT3  eulerAngles = { 0.f, 0.f, 0.f };
        DirectX::XMFLOAT3  probeSpacing = { 0.f, 0.f, 0.f };

        DirectX::XMINT3    probeCounts = { 0, 0, 0 };

        uint32_t           probeNumRays = 0;
        uint32_t           probeNumIrradianceTexels = 0;
        uint32_t           probeNumDistanceTexels = 0;

        float              probeHysteresis = 0.f;
        bool               unbiasedBlend = false;  // blend the history without a bias to dark (DDGIVolumeDesc::probeBlendingUnbiased)
        float              probeMaxRayDistance = 0.f;
        float              probeNormalBias = 0.f;
        float              probeViewBias = 0.f;
        float              probeIrradianceThreshold = 0.f;
        float              probeBrightnessThreshold = 0.f;
        float              probeVariabilityThreshold = 0.f;

        float              probeMinFrontfaceDistance = 0.f;

        DDGIVolumeTextures textureFormats;

        // Visualization
        uint32_t           probeType = 0;
        float              probeRadius = 1.f;
        float              probeDistanceDivisor = 1.f;
        float              probeRayDataScale = 1.f;
        float              probeIrradianceScale = 1.f;
        float              probeDistanceScale = 1.f;
        float              probeDataScale = 1.f;
        float              probeVariabilityScale = 1.f;

        rtxgi::EDDGIVolumeProbeVisType probeVisType = rtxgi::EDDGIVolumeProbeVisType::Default;
    };

    struct DDGI
    {
        bool enabled = true;
        // The global illumination method: DDGI (the volumes) or split radiance cascades (SplitRC.hlsl; RTXGI_SRC=1 at
        // launch selects it, the UI switches); Split RC needs software voxels (the voxel configs)
        bool splitRC = false;
        bool srcAvailable = false;        // (set by the DDGI pass: its shaders compiled)
        bool srcCatchUp = true;           // newly seen probes' catch-up rays
        bool reload = false;
        bool showProbes = false;
        bool showTextures = false;
        bool showIndirect = false;
        bool insertPerfMarkers = true;
        bool shaderExecutionReordering = false;
        uint32_t selectedVolume = 0;
        std::vector<DDGIVolume> volumes;

        // Camera-centred cascades: ddgi.cascades.count > 0 replaces the configured volumes with this many
        // scrolling volumes, volume 0 being their template. Each cascade doubles the probe spacing of the last.
        uint32_t           cascadeCount = 0;
        bool               cascadesEnabled = true;              // false: the configured volumes instead (the proxy keeps following the camera)
        bool               rebuild = false;                     // recreate the volumes (cascadesEnabled changed)
        std::vector<DDGIVolume> configuredVolumes;              // the config file's volumes, before the cascades replace them
        DirectX::XMINT3    cascadeProbeCounts = { 16, 8, 16 };  // world space, as volume probe counts
        float              cascadeProbeSpacing = 2.f;           // of the finest cascade
        float              cascadeRayLength = 1.f;              // a cascade's ray length, in cascade widths (the coarsest: always 1)
        bool               cascadeTimeSliced = true;            // trace and blend one cascade a frame, in turn

        // Assassin's Creed style probe updates (ddgi.ac.*): every volume every frame, a budget of probes chosen by
        // priority: new probes (scrolled in, or never traced) traced first, all of them (over the budget if need be); then of
        // what is left, traceShare traced in turn (round robin over all probes, the biggest cascade first), the rest
        // lit again from their cached hits (lighting only, round robin the same way)
        bool               acProbeUpdates = true;
        uint32_t           acProbeBudget = 512;
        float              acTraceShare = 0.16f;
        uint32_t           acNewTraces = 4;     // a new probe's traces before the round robin (relocation and classification settle)
        uint32_t           acRaysPerFrame = 0;  // (not 0) every probe every frame: this many of its rays traced, a fixed set (its rest kept), new probes all
        float              acRpfHysteresis = 0.f; // (raysPerFrame) the blend's hysteresis (the rays are a running window already)
        float              acRpfWindow = 1.f;   // (raysPerFrame) the blend's running mean over about this many full sets of rays
        bool               acRpfSliceBlend = false; // (raysPerFrame) blend only the frame's slice (cheaper, wobbles); off: every ray, no hysteresis but rpfHysteresis
        uint32_t           acRpfBlendEvery = 1; // (raysPerFrame, full blend) a probe blended every this many frames, in turn
        float              acRpfBlendThreshold = 0.01f; // (raysPerFrame, full blend) > 0: a probe blended only when a traced ray changed by more than this (radiance, [0, 1]) or 5% of the spacing (distance); 0: every rpfBlendEvery frames
        int                acRayMode = 0;       // ddgi.ac.rayMode: the probes' rays 0: per probe (spherical Fibonacci), 1: per probe on the lattice, 2: lattice segments (raysPerFrame), 3: lattice lines (raysPerFrame); env RTXGI_LATTICE / RTXGI_SW_SEGMENTS / RTXGI_SW_LINES set it before the file
        bool               acDynamic = true;    // ddgi.ac.dynamic: probes near moving objects traced every frame (up to the trace share)
        DirectX::XMFLOAT3  cascadeAnchor = { 0.f, 0.f, 0.f };   // the active camera, set each frame
        std::vector<rtxgi::AABB> movingBounds;                  // the moving instances' world boxes, set each frame
    };

    // ------------------------------------------------

    struct PostProcessTonemapping
    {
        bool enabled = false;
    };

    struct PostProcessDithering
    {
        bool enabled = false;
    };

    struct PostProcessExposure
    {
        bool  enabled = false;
        float fstops = 1.f;
    };

    struct PostProcessGamma
    {
        bool enabled = false;
    };

    struct PostProcess
    {
        bool enabled = true;
        bool reload = false;
        PostProcessTonemapping tonemap;
        PostProcessDithering dither;
        PostProcessExposure exposure;
        PostProcessGamma gamma;
    };

    struct RTAO
    {
        bool  enabled = true;
        bool  visualize = false;
        bool  reload = false;
        float rayLength = 1.f;
        float rayNormalBias = 0.0001f;
        float rayViewBias = 0.0001f;
        float powerLog = -1.f;
        float filterDistanceSigma = 10.f;
        float filterDepthSigma = 0.25f;
    };

    struct PathTrace
    {
        bool  enabled = false;
        bool  antialiasing = false;
        bool  progressive = true;
        bool  shaderExecutionReordering = false;
        bool  reload = false;
        float rayNormalBias = 0.001f;
        float rayViewBias = 0.001f;
        uint32_t numBounces = 1;
        uint32_t samplesPerPixel = 1;
    };

    struct Light
    {
        std::string name = "";
        ELightType type  = ELightType::DIRECTIONAL;

        DirectX::XMFLOAT3 position = { 0.f, 0.f, 0.f };
        DirectX::XMFLOAT3 direction = { 0.f, 0.f, 0.f };
        DirectX::XMFLOAT3 color = { 1.f, 1.f, 1.f };

        float power = 1.f;
        float radius = 0.f;
        float umbraAngle = 0.f;
        float penumbraAngle = 0.f;
    };

    struct Camera
    {
        std::string name = "";
        DirectX::XMFLOAT3 position = { 0.f, 0.f, 0.f };
        float fov = 45.f;
        float yaw = 0.f;
        float pitch = 0.f;
        float aspect = 0.f;
    };

    struct Scene
    {
        std::string name = "";
        std::string path = "";
        std::string file = "";
        std::string screenshotPath = "";
        DirectX::XMFLOAT3 skyColor = { 0.f, 0.f, 0.f };
        float skyIntensity = 1.f;

        // A moving test cube (scene.movingCube.*): it slides between center - travel and center + travel
        bool movingCube = false;
        DirectX::XMFLOAT3 movingCubeCenter = { 0.f, 0.5f, 0.f };
        float movingCubeSize = 1.f;
        DirectX::XMFLOAT3 movingCubeTravel = { 6.f, 0.f, 0.f };
        float movingCubePeriod = 10.f;  // seconds, at 60 frames each
        DirectX::XMFLOAT3 movingCubeAlbedo = { 0.1f, 0.5f, 0.1f };
        DirectX::XMFLOAT3 movingCubeEmissive = { 0.f, 3.f, 0.f };

        // An open world test: the scene's instances copied over a tile x tile grid on the ground plane (the copies are
        // instances, like the moving cube's, but still: cluster LOD probe rays and hardware ray tracing see them all)
        uint32_t tile = 1;
        uint32_t scatter = 0;                  // the dense scene test: this many small cubes across the scene, each an instance
        float rotate = 0.f;                    // the rotation test: every instance turned this many degrees about the vertical through the origin
        bool rotateRandom = false;             // instead: each tile copy and scattered cube about its own centre, by its own angle and axis
        float scatterRest = 0.f;               // seconds the moving ones rest between stretches of moving (0: they never rest); at rest they are merged into the static scene
        float streamRadius = 0.f;              // tile copies and scattered objects farther than this from the camera are streamed out (0: all are loaded)
        float scatterMoving = 0.f;             // the fraction of them that move
        float tileSpacing = 0.f;               // world units between copies; 0: the scene's extent and a tenth

        std::vector<Camera> cameras;
        std::vector<Light> lights;
    };

    struct Input
    {
        bool  invertPan = true;
        float movementSpeed = 1.f;
        float rotationSpeed = 1.f;
    };

    struct Shaders
    {
        bool  warningsAsErrors = true;      // treat warnings as errors
        bool  disableOptimizations = false; // disable optimizations
        bool  disableValidation = false;    // disable validation
        bool  shaderSymbols = false;        // include symbols in shader blobs
        bool  lifetimeMarkers = false;      // enable variable lifetime markers
    };

    struct Application
    {
        int         width = 1280;
        int         height = 720;
        bool        vsync = true;
        bool        softwareRT = false;     // trace with the TinyBVH compute path instead of DXR
        bool        softwareProxy = true;  // software probe rays trace a meshoptimizer-simplified proxy with baked vertex albedo
        bool        softwareClusters = true; // software probe rays trace a cluster LOD cut, its one BVH rebuilt on a worker thread
        bool        softwareVoxels = false;  // prototype: software probe rays trace the static scene as a voxel clipmap (shaders/include/SWVoxel.hlsl), moving instances as triangles
        float       clusterError = 4.0f;      // cluster LOD: the largest error kept, over the distance from the camera
        uint32_t    clusterTriangles = 128;
        bool        clusterMergePrimitives = true; // cluster LOD: one DAG a mesh, across its primitives (Nanite); false: a DAG a primitive   // cluster LOD: triangles a cluster (meshoptimizer clusterlod, at most 256)
        bool        dx11Compatible = true;     // cluster LOD probe rays use fixed bindings and baked attributes only (Direct3D 11 class); 0: the bindless Direct3D 12 path, which allows clusterBaked=0 and clusterAlpha=0
        bool        clusterBaked = true;       // cluster LOD hits are shaded from attributes baked per cluster triangle: no textures at trace time
        uint32_t    clusterAlpha = 1;          // cluster LOD alpha tested triangles: 0 texture alpha test, 1 dithered baked coverage, 2 opaque at half coverage (1 and 2 need clusterBaked)
        uint32_t    clusterInstanceMaxClusters = 256; // cluster LOD: meshes up to this size get moving-instance BLASes at load
        float       clusterJumpDistance = 16.f;       // cluster LOD: a camera move over this in a frame is a teleport
        uint32_t    clusterRebuildCooldown = 30; // cluster LOD: frames before a cell is rebuilt again only for instances that came to rest in it or left it
        float       clusterOwnSize = 8.f;      // cluster LOD: instances this large (diameter, world units) get their own object space BVH; smaller ones merge by grid cell
        float       clusterCellSize = 64.f;    // cluster LOD: the grid the static scene's cut is split over, world units
        uint32_t    clusterArenaTris = 1000000; // cluster LOD: triangles the cells' arena has room for
        float       instanceCullSize = 0.004f; // software RT: skip instances whose bounding radius is under this times their distance from the camera (emissive ones excepted); 0: off
        bool        clusterInstanceLod = true; // cluster LOD: moving instances trace a LOD BLAS picked by their distance (off: full detail)
        float       proxyError = 0.05f;     // proxy simplification: the largest geometric error, in world units
        float       proxyRatio = 0.f;       // proxy simplification: stop at this share of the triangles (0: only the error limits it)
        bool        proxySloppy = false;    // proxy simplification: meshopt_simplifySloppy (ignores topology; much coarser)
        bool        proxyRebake = false;    // rebake the proxy's vertex albedo every frame (to time the bake)
        float       proxyCull = 12.f;         // > 0: cull-only proxy levels: pieces smaller than this x the level error are dropped, the rest kept exactly
        bool        proxyBlueNoise = true;
        bool        proxyBakeFootprint = true; // vertex albedo bake: footprint filtered samples on an adaptive grid (else 8 x 8 at the probe rays' mip)  // dithered alpha: blue noise thresholds (else hashed white noise)
        bool        proxyAlphaDither = true; // alpha tested proxy triangles keep their size and are hit with their baked coverage as probability (else shrunk to it, opaque); used at load
        int         rtDebugView = 0;        // 0: off, 1: albedo, 2: triangles, 3: sun shadow, 4/5: cluster LOD levels/clusters (the probe rays' scene)
        bool        fullscreen = false;
        bool        showUI = true;
        bool        showPerf = false;
        bool        benchmarkRunning = false;

        uint32_t    benchmarkProgress = 0;

        std::string filepath = "";
        std::string root = "";
        std::string rtxgi = "";
        std::string title = "";
        std::string api = "";
        std::string gpuName = "";

        ERenderMode renderMode = ERenderMode::DDGI;
    };

    struct Config
    {
        Application   app;
        Shaders       shaders;
        Input         input;
        Scene         scene;
        PathTrace     pathTrace;
        DDGI          ddgi;
        RTAO          rtao;
        PostProcess   postProcess;
    };

    bool ParseCommandLine(const std::vector<std::string>& arguments, Config& config, std::ofstream& log);
    bool Load(Config& config, std::ofstream& log);
    void ExpandDDGICascades(Config& config);
    uint32_t ActiveDDGICascades(const Config& config);
}
