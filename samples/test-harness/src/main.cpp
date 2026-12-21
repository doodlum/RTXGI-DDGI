/*
* Copyright (c) 2019-2023, NVIDIA CORPORATION.  All rights reserved.
*
* NVIDIA CORPORATION and its licensors retain all intellectual property
* and proprietary rights in and to this software, related documentation
* and any modifications thereto.  Any use, reproduction, disclosure or
* distribution of this software and related documentation without an express
* license agreement from NVIDIA CORPORATION is strictly prohibited.
*/

#include <chrono>
#include <algorithm>
#include "Common.h"
#include <cstdio>
#include "Configs.h"
#include "Scenes.h"
#include "Inputs.h"
#include "Instrumentation.h"
#include "Graphics.h"
#include "UI.h"
#include "Window.h"
#include "Benchmark.h"
#include "imgui.h"

#include "graphics/PathTracing.h"
#include "graphics/GBuffer.h"
#include "graphics/DDGI.h"
#include "graphics/DDGIVisualizations.h"
#include "graphics/RTAO.h"
#include "graphics/Composite.h"

#include <filesystem>
#include <algorithm>
#include <string>


// Why a main loop step failed: the D3D12 device's removed reason, if it was removed
static std::string DeviceRemovedReason(Graphics::Globals& gfx)
{
#if defined(API_D3D12)
    if (gfx.device)
    {
        static bool reported = false;
        if (!reported && FAILED(gfx.device->GetDeviceRemovedReason())) { reported = true; Graphics::D3D12::ReportDeviceRemoved(gfx); }
        char text[64];
        snprintf(text, sizeof(text), " (device removed reason 0x%08X)", static_cast<unsigned>(gfx.device->GetDeviceRemovedReason()));
        return text;
    }
#endif
    return "";
}

#if _WIN32
extern "C" { __declspec(dllexport) extern const UINT D3D12SDKVersion = 606; }
extern "C" { __declspec(dllexport) extern const char* D3D12SDKPath = u8".\\D3D12\\"; }
#endif

void StoreImages(
    Inputs::EInputEvent& event,
    Configs::Config& config,
    Graphics::Globals& gfx,
    Graphics::GlobalResources& gfxResources,
    Graphics::RTAO::Resources& rtao,
    Graphics::DDGI::Resources& ddgi)
{
    if(config.app.benchmarkRunning) return; // Not allowed while benchmark is running

    std::filesystem::create_directories(config.scene.screenshotPath.c_str());

    if (event == Inputs::EInputEvent::SCREENSHOT)
    {
        Graphics::WriteBackBufferToDisk(gfx, config.scene.screenshotPath);
        event = Inputs::EInputEvent::NONE;
    }
    else if (event == Inputs::EInputEvent::SAVE_IMAGES)
    {
        Graphics::GBuffer::WriteGBufferToDisk(gfx, gfxResources, config.scene.screenshotPath);
        Graphics::RTAO::WriteRTAOBuffersToDisk(gfx, gfxResources, rtao, config.scene.screenshotPath);
        Graphics::DDGI::WriteVolumesToDisk(gfx, gfxResources, ddgi, config.scene.screenshotPath);
        event = Inputs::EInputEvent::NONE;
    }
}

/**
 * Run the Test Harness.
 */
int Run(const std::vector<std::string>& arguments)
{
    std::ofstream log;
    log.open("log.txt", std::ios::out);
    log << std::unitbuf; // write through, so a crash leaves the log up to the step that failed
    if (!log.is_open()) return EXIT_FAILURE;

    // Global Data Structures
    Configs::Config config;
    Scenes::Scene scene;

    // Graphics Globals
    Graphics::Globals gfx;
    Graphics::GlobalResources gfxResources;

    // Graphics Workloads
    Graphics::PathTracing::Resources pt;
    Graphics::GBuffer::Resources gbuffer;
    Graphics::DDGI::Resources ddgi;
    Graphics::DDGI::Visualizations::Resources ddgiVis;
    Graphics::RTAO::Resources rtao;
    Graphics::Composite::Resources composite;
    Graphics::UI::Resources ui;

    // Performance Timers
    Instrumentation::Stat startupShutdown;
    Instrumentation::Performance perf;
    Instrumentation::Stat* frameStat = perf.AddCPUStat("Frame");
    Instrumentation::Stat* waitStat = perf.AddCPUStat("Wait For GPU");
    Instrumentation::Stat* resetStat = perf.AddCPUStat("Reset");
    Instrumentation::Stat* timestampBeginStat = perf.AddCPUStat("TimestampBegin");
    Instrumentation::Stat* inputStat = perf.AddCPUStat("Input");
    Instrumentation::Stat* updateStat = perf.AddCPUStat("Update");
    perf.AddGPUStat("Frame");

    Benchmark::BenchmarkRun benchmarkRun;

    CPU_TIMESTAMP_BEGIN(&startupShutdown);

    // Parse the command line and get the config file path
    log << "Parsing command line...";
    if (!Configs::ParseCommandLine(arguments, config, log))
    {
        log << "Failed to parse the command line!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";

    // Load and parse the config file
    log << "Loading config file...";
    if (!Configs::Load(config, log))
    {
        log.close();
        return EXIT_FAILURE;
    }
    // RTXGI_SRC=1: start with split radiance cascades as the GI method (the UI switches between it and DDGI)
    if (const char* src = std::getenv("RTXGI_SRC")) config.ddgi.splitRC = std::atoi(src) != 0;
    log << "done.\n";
    // RTXGI_SHOW_INDIRECT=1 (testing): only the indirect light shown, as the UI's "Show Indirect Lighting", so images
    // of the two paths compare the probes' light without the screen's own direct light and shadows
    if (const char* gatherBlock = std::getenv("RTXGI_GATHER_BLOCK")) config.ddgi.gatherBlock = std::atoi(gatherBlock) != 0;
    if (const char* blockSize = std::getenv("RTXGI_GATHER_BLOCK_SIZE")) config.ddgi.gatherBlockSize = static_cast<uint32_t>(std::atoi(blockSize));
    if (const char* showIndirect = std::getenv("RTXGI_SHOW_INDIRECT")) config.ddgi.showIndirect = std::atoi(showIndirect) != 0;
    // RTXGI_SHOW_PROBES=1 (testing): the probe visualization on, as the UI's "Probe Visualization"
    if (const char* showProbes = std::getenv("RTXGI_SHOW_PROBES")) config.ddgi.showProbes = std::atoi(showProbes) != 0;

    // Create a window
    log << "Creating a window...";
    if(!Windows::Create(config, gfx.window))
    {
        log << "\nFailed to create the window!";
        log.close();
        return EXIT_FAILURE;
    }

    log << "done.\n";

    // Input
    log << "Initializing input system...";
    Inputs::Input input;
    int seqIndex = -1; // RTXGI_SCREENSHOT_SEQ: the index of the shot taken this frame
    if(!Inputs::Initialize(gfx.window, input, config, scene))
    {
        log << "\nFailed to initialize input!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";

    // Create a device
    log << "Creating graphics device...";
    if (!Graphics::CreateDevice(gfx, config))
    {
        log << "\nFailed to create the graphics device!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";

#ifdef GPU_COMPRESSION
    // Initialize the texture system
    log << "Initializing texture system...";
    if (!Textures::Initialize())
    {
        log << "\nFailed to initialize texture system!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";
#endif

    // Initialize the scene
    log << "Initializing the scene...";
    if (!Scenes::Initialize(config, scene, log))
    {
        log << "\nFailed to initialize the scene!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";

    // Initialize the graphics system
    log << "Initializing graphics...";
    if (!Graphics::Initialize(config, scene, gfx, gfxResources, log))
    {
        log << "\nFailed to initialize graphics!";
        log.close();
        return EXIT_FAILURE;
    }

    // Initialize the graphics workloads
    CHECK(Graphics::PathTracing::Initialize(gfx, gfxResources, pt, perf, log), "initialize path tracing workload!\n", log);
    CHECK(Graphics::GBuffer::Initialize(gfx, gfxResources, gbuffer, perf, log), "initialize gbuffer workload!\n", log);
    CHECK(Graphics::DDGI::Initialize(gfx, gfxResources, ddgi, config, perf, log), "initialize dynamic diffuse global illumination workload!\n", log);
    CHECK(Graphics::DDGI::Visualizations::Initialize(gfx, gfxResources, ddgi, ddgiVis, perf, config, log), "initialize dynamic diffuse global illumination visualization workload!\n", log);
    CHECK(Graphics::RTAO::Initialize(gfx, gfxResources, rtao, perf, log), "initialize ray traced ambient occlusion workload!\n", log);
    CHECK(Graphics::Composite::Initialize(gfx, gfxResources, composite, perf, log), "initialize composition workload!\n", log);

    // Initialize the user interface system
    log << "Initializing user interface...";
    if (!Graphics::UI::Initialize(gfx, gfxResources, ui, perf, log))
    {
        log << "\nFailed to initialize user interface!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done.\n";

    log << "Post initialization...";
    if (!Graphics::PostInitialize(gfx, log))
    {
        log << "\nFailed post-initialize!";
        log.close();
        return EXIT_FAILURE;
    }
    log << "done\n";

    // Add a few more CPU stats
    Instrumentation::Stat* timestampEndStat = perf.AddCPUStat("TimestampEnd");
    Instrumentation::Stat* submitStat = perf.AddCPUStat("Submit");
    Instrumentation::Stat* presentStat = perf.AddCPUStat("Present");

    CPU_TIMESTAMP_END(&startupShutdown);
    log << "Startup complete in " << startupShutdown.elapsed << " milliseconds\n";

    log << "Main loop...\n";
    std::flush(log);

    // Main loop
    while(!glfwWindowShouldClose(gfx.window))
    {
        CPU_TIMESTAMP_BEGIN(frameStat);
        // RTXGI_LOG_SLOW_FRAME=<ms>: a frame longer than that is logged by phase (to frame-slow.txt), for hunting hitches
        static const double slowFrameMs = std::getenv("RTXGI_LOG_SLOW_FRAME") ? std::atof(std::getenv("RTXGI_LOG_SLOW_FRAME")) : 0.0;
        std::chrono::high_resolution_clock::time_point phase[12]; ULONG64 cycles[12] = {}; int phases = 0;
        const auto mark = [&]() { if (slowFrameMs > 0.0 && phases < 12) { QueryThreadCycleTime(GetCurrentThread(), &cycles[phases]); phase[phases++] = std::chrono::high_resolution_clock::now(); } };
        mark();

        // Wait for the previous frame's GPU work to complete
        CPU_TIMESTAMP_BEGIN(waitStat);
        if (!Graphics::WaitForPrevGPUFrame(gfx)) { log << "GPU took too long to complete, device removed!"; break; }
        CPU_TIMESTAMP_ENDANDRESOLVE(waitStat);
        mark();

        // Move to the next frame and reset the frame's command list
        CPU_TIMESTAMP_BEGIN(resetStat);
        if (!Graphics::MoveToNextFrame(gfx)) { log << "\nMain loop: Graphics::MoveToNextFrame failed" << DeviceRemovedReason(gfx); break; }
        if (!Graphics::ResetCmdList(gfx)) { log << "\nMain loop: Graphics::ResetCmdList failed" << DeviceRemovedReason(gfx); break; }
        CPU_TIMESTAMP_ENDANDRESOLVE(resetStat);

        CPU_TIMESTAMP_BEGIN(timestampBeginStat);
    #ifdef GFX_PERF_INSTRUMENTATION
        if (!Graphics::UpdateTimestamps(gfx, gfxResources, perf)) { log << "\nMain loop: Graphics::UpdateTimestamps failed" << DeviceRemovedReason(gfx); break; }
        Graphics::BeginFrame(gfx, gfxResources, perf);
    #endif
        CPU_TIMESTAMP_ENDANDRESOLVE(timestampBeginStat);

        // Reload shaders, recreate PSOs, and update shader tables
        {
        #if defined(API_D3D12)
            // The probe rays' geometry switched (BVH or voxels): the ray tracing debug view's shader follows it
            {
                static bool lastVoxels = gfx.softwareVoxels;
                if (lastVoxels != gfx.softwareVoxels)
                {
                    lastVoxels = gfx.softwareVoxels;
                    Graphics::WaitForGPU(gfx);
                    if (!Graphics::GBuffer::Reload(gfx, gfxResources, gbuffer, log)) { log << "\nMain loop: Graphics::GBuffer::Reload failed" << DeviceRemovedReason(gfx); break; }
                }
            }
        #endif
            if (config.pathTrace.reload)
            {
                if (!Graphics::PathTracing::Reload(gfx, gfxResources, pt, log)) { log << "\nMain loop: Graphics::PathTracing::Reload failed" << DeviceRemovedReason(gfx); break; }
                config.pathTrace.reload = false;
            }

            // Switch between the DDGI cascades and the configured volumes: recreate DDGI and its visualizations
            if (config.ddgi.rebuild)
            {
                log << "Switching DDGI to " << (config.ddgi.cascadesEnabled ? "the cascades" : "the configured volumes") << "...";
                Graphics::WaitForGPU(gfx);
                // Drop their timing stats: Initialize adds them again
                Instrumentation::Stat* old[] = { ddgi.cpuStat, ddgi.gpuStat, ddgi.classifyStat, ddgi.rtStat, ddgi.blendStat, ddgi.relocateStat,
                    ddgi.lightingStat, ddgi.variabilityStat, ddgiVis.cpuStat, ddgiVis.gpuProbeStat, ddgiVis.gpuTextureStat };
                for (Instrumentation::Stat* stat : old)
                {
                    if (!stat) continue;
                    for (auto* list : { &perf.cpuTimes, &perf.gpuTimes })
                        list->erase(std::remove(list->begin(), list->end(), stat), list->end());
                    delete stat;
                }
                Graphics::DDGI::Visualizations::Cleanup(gfx, ddgiVis);
                Graphics::DDGI::Cleanup(gfx, ddgi);
                ddgiVis = Graphics::DDGI::Visualizations::Resources();
                ddgi = Graphics::DDGI::Resources();
                Configs::ExpandDDGICascades(config);
                if (!Graphics::DDGI::Initialize(gfx, gfxResources, ddgi, config, perf, log)) { log << "\nMain loop: Graphics::DDGI::Initialize failed" << DeviceRemovedReason(gfx); break; }
                if (!Graphics::DDGI::Visualizations::Initialize(gfx, gfxResources, ddgi, ddgiVis, perf, config, log)) { log << "\nMain loop: Graphics::DDGI::Visualizations::Initialize failed" << DeviceRemovedReason(gfx); break; }
            #if defined(API_D3D12)
                // The new volumes' textures hold whatever their memory held: they start as after a jump (cleared, relocation
                // and classification from the grid, every probe traced in full). At launch the cluster cut going live did this.
                gfxResources.swClusterJumped = true;
            #endif
                config.ddgi.rebuild = false;
                log << "done.\n" << std::flush;
            }

            if (config.ddgi.reload)
            {
                if (!Graphics::DDGI::Reload(gfx, gfxResources, ddgi, config, log)) { log << "\nMain loop: Graphics::DDGI::Reload failed" << DeviceRemovedReason(gfx); break; }
                if (!Graphics::DDGI::Visualizations::Reload(gfx, gfxResources, ddgi, ddgiVis, config, log)) { log << "\nMain loop: Graphics::DDGI::Visualizations::Reload failed" << DeviceRemovedReason(gfx); break; }
                config.ddgi.reload = false;
            }

            if (config.rtao.reload)
            {
                if (!Graphics::RTAO::Reload(gfx, gfxResources, rtao, log)) { log << "\nMain loop: Graphics::RTAO::Reload failed" << DeviceRemovedReason(gfx); break; }
                config.rtao.reload = false;
            }

            if (config.postProcess.reload)
            {
                if (!Graphics::Composite::Reload(gfx, gfxResources, composite, log)) { log << "\nMain loop: Graphics::Composite::Reload failed" << DeviceRemovedReason(gfx); break; }
                config.postProcess.reload = false;
            }
        }

        CPU_TIMESTAMP_BEGIN(inputStat);

        glfwPollEvents();

        // Exit the application
        if (input.event == Inputs::EInputEvent::QUIT) break;

        // Initialize the benchmark
        if (!config.app.benchmarkRunning && input.event == Inputs::EInputEvent::RUN_BENCHMARK)
        {
            Benchmark::StartBenchmark(benchmarkRun, perf, config, gfx);
            input.event = Inputs::EInputEvent::NONE;
        }

        // Handle mouse and keyboard input
        Inputs::PollInputs(gfx.window);

        // Reset the frame number on camera movement (for path tracer accumulation reset)
        if (input.event == Inputs::EInputEvent::CAMERA_MOVEMENT)
        {
            gfx.frameNumber = 1;
            input.event = Inputs::EInputEvent::NONE;
        }

        CPU_TIMESTAMP_ENDANDRESOLVE(inputStat);

        // RTXGI_CAMERA_WALK=<frames>: the camera walks +-6 m along x (Sponza's nave) over that period (testing)
        static float cameraJumpOffset = 0.f; // (RTXGI_CAMERA_JUMP's, for the walk to go on from where the jump landed)
        {
            static const char* walk = std::getenv("RTXGI_CAMERA_WALK");
            static bool haveBase = false;
            static float baseX = 0.f;
            if (walk && std::atoi(walk) > 0)
            {
                Scenes::Camera& camera = scene.cameras[scene.activeCamera];
                if (!haveBase) { baseX = camera.data.position.x; haveBase = true; }
                static const char* amp = std::getenv("RTXGI_CAMERA_WALK_AMP"); // its half-length, default 6
                camera.data.position.x = baseX + cameraJumpOffset + (amp ? static_cast<float>(std::atof(amp)) : 6.f) * std::sin(6.2831853f * gfx.frameCounter / std::atoi(walk));
                // RTXGI_CAMERA_MOVE_RESET=1: the walk resets the frame number every frame, as camera input does (testing)
                static const char* moveReset = std::getenv("RTXGI_CAMERA_MOVE_RESET");
                if (moveReset && std::atoi(moveReset)) gfx.frameNumber = 1;
            }
        }

        {
            // RTXGI_CAMERA_POSE="<x> <y> <z> <yaw> <pitch>": the camera put there on the first frame (testing: a view from the
            // log's "camera 0 at" lines)
            static bool posed = false;
            static const char* pose = std::getenv("RTXGI_CAMERA_POSE");
            float px = 0.f, py = 0.f, pz = 0.f, pyaw = 0.f, ppitch = 0.f;
            if (!posed && pose && sscanf(pose, "%f %f %f %f %f", &px, &py, &pz, &pyaw, &ppitch) == 5)
            {
                Scenes::Camera& camera = scene.cameras[scene.activeCamera];
                camera.data.position = { px, py, pz };
                camera.yaw = pyaw;
                camera.pitch = ppitch;
                Scenes::UpdateCamera(camera);
                posed = true;
            }
        }

        {
            // RTXGI_LIGHT_STEP="<frame> <scale>": the sun's power scaled at that frame (testing: how fast the indirect light follows)
            static const char* step = std::getenv("RTXGI_LIGHT_STEP");
            uint32_t at = 0; float scale = 1.f;
            if (step && sscanf(step, "%u %f", &at, &scale) == 2 && gfx.frameCounter == at && !scene.lights.empty())
            {
                scene.lights[0].data.power *= scale;
                scene.lights[0].dirty = true;
            }
        }

        {
            // RTXGI_CAMERA_SPIN="<frame> <frames> <degrees>": the camera turns (yaw) that many degrees a frame for that many
            // frames from that frame (testing: a fast turn's newly seen surfaces)
            static const char* spin = std::getenv("RTXGI_CAMERA_SPIN");
            unsigned from = 0, count = 0; float degrees = 0.f;
            if (spin && sscanf(spin, "%u %u %f", &from, &count, &degrees) == 3 && gfx.frameCounter >= from && gfx.frameCounter < from + count)
            {
                Scenes::Camera& camera = scene.cameras[scene.activeCamera];
                camera.yaw += degrees;
                if (camera.yaw >= 360.f) camera.yaw -= 360.f;
                Scenes::UpdateCamera(camera);
            }
        }

        {
            // RTXGI_CAMERA_JUMP="<frame> <metres>": the camera teleports along x at that frame, and back 200 frames later (testing)
            static const char* jumpAt = std::getenv("RTXGI_CAMERA_JUMP");
            unsigned frame = 0; float metres = 0.f;
            if (jumpAt && sscanf(jumpAt, "%u %f", &frame, &metres) == 2)
            {
                Scenes::Camera& camera = scene.cameras[scene.activeCamera];
                if (gfx.frameNumber == frame) { camera.data.position.x += metres; cameraJumpOffset += metres; }
                if (gfx.frameNumber == frame + 200) { camera.data.position.x -= metres; cameraJumpOffset -= metres; }
            }
        }

        {
            // RTXGI_WORLD_CHANGE=<frame>: the application's "the world changed" call at that frame, the camera where it was (testing)
            static const char* changeAt = std::getenv("RTXGI_WORLD_CHANGE");
            if (changeAt && gfx.frameNumber == static_cast<uint32_t>(std::atoi(changeAt))) gfxResources.swWorldChanged = true;
        }

        // Update the simulation / constant buffers
        mark();
        CPU_TIMESTAMP_BEGIN(updateStat);
        Graphics::Update(gfx, gfxResources, config, scene);
        CPU_TIMESTAMP_ENDANDRESOLVE(updateStat);
        mark();

        if(config.app.renderMode == ERenderMode::PATH_TRACE)
        {
            Graphics::PathTracing::Update(gfx, gfxResources, pt, config);
            Graphics::PathTracing::Execute(gfx, gfxResources, pt);
        }
        else if(config.app.renderMode == ERenderMode::DDGI)
        {
            // GBuffer
            Graphics::GBuffer::Update(gfx, gfxResources, gbuffer, config);
            Graphics::GBuffer::Execute(gfx, gfxResources, gbuffer);
            mark();

            // RTXGI: DDGI
            {
                const auto& camera = scene.GetActiveCamera().data.position;
                config.ddgi.cascadeAnchor = { camera.x, camera.y, camera.z };
                // RTXGI_ANCHOR_SWAY=<frames>: the cascades' anchor sways +-6 m along x over that period, the view still
                // (for testing how the cascades take scrolling)
                static const char* sway = std::getenv("RTXGI_ANCHOR_SWAY");
                static const char* swayStop = std::getenv("RTXGI_ANCHOR_SWAY_STOP");  // (the sway's last frame: it holds there)
                const uint64_t swayFrame = (swayStop && std::atoi(swayStop) > 0) ? (std::min)(static_cast<uint64_t>(gfx.frameNumber), static_cast<uint64_t>(std::atoi(swayStop))) : static_cast<uint64_t>(gfx.frameNumber);
                if (sway && std::atoi(sway) > 0) config.ddgi.cascadeAnchor.x += 6.f * std::sin(6.2831853f * swayFrame / std::atoi(sway));
                // The moving instances, for the probe schedule (the probes around them are traced every frame) and the
                // volumes' convergence (a volume with one moving in it keeps updating)
                config.ddgi.movingBounds.clear();
                for (const Scenes::MeshInstance& instance : scene.instances)
                    if (instance.dynamic && instance.moving) config.ddgi.movingBounds.push_back(instance.boundingBox);
            }
            Graphics::DDGI::Update(gfx, gfxResources, ddgi, config);
            Graphics::DDGI::Execute(gfx, gfxResources, ddgi);
            mark();

            // RTXGI: DDGI Visualizations
            Graphics::DDGI::Visualizations::Update(gfx, gfxResources, ddgiVis, config);
            Graphics::DDGI::Visualizations::Execute(gfx, gfxResources, ddgiVis);

            // Ray Traced Ambient Occlusion
            Graphics::RTAO::Update(gfx, gfxResources, rtao, config);
            Graphics::RTAO::Execute(gfx, gfxResources, rtao);

            // Composite & Post Processing
            Graphics::Composite::Update(gfx, gfxResources, composite, config);
            Graphics::Composite::Execute(gfx, gfxResources, composite);
        }

        // UI
        CPU_TIMESTAMP_BEGIN(perf.cpuTimes[Instrumentation::EStatIndex::UI]);
        Graphics::UI::Update(gfx, ui, config, input, scene, ddgi.volumes, perf);
        Graphics::UI::Execute(gfx, gfxResources, ui, config);
        CPU_TIMESTAMP_ENDANDRESOLVE(perf.cpuTimes[Instrumentation::EStatIndex::UI]);
        mark();

        // GPU Timestamps
        CPU_TIMESTAMP_BEGIN(timestampEndStat);
    #ifdef GFX_PERF_INSTRUMENTATION
        Graphics::EndFrame(gfx, gfxResources, perf);
        Graphics::ResolveTimestamps(gfx, gfxResources, perf);
    #endif
        CPU_TIMESTAMP_ENDANDRESOLVE(timestampEndStat);

        // Submit
        CPU_TIMESTAMP_BEGIN(submitStat);
        if (!Graphics::SubmitCmdList(gfx)) { log << "\nMain loop: Graphics::SubmitCmdList failed" << DeviceRemovedReason(gfx); break; }
        CPU_TIMESTAMP_ENDANDRESOLVE(submitStat);
        mark();

        // Present
        CPU_TIMESTAMP_BEGIN(presentStat);
        if (!Graphics::Present(gfx)) continue;
        CPU_TIMESTAMP_ENDANDRESOLVE(presentStat);
        CPU_TIMESTAMP_ENDANDRESOLVE(frameStat); // end of frame
        mark();
        if (slowFrameMs > 0.0 && phases >= 2 && std::chrono::duration<double, std::milli>(phase[phases - 1] - phase[0]).count() > slowFrameMs)
        {
            // (with the DDGI path: wait, misc, update, gbuffer, ddgi, rest + UI, timestamps + submit, present)
            static std::ofstream slowFrames("frame-slow.txt");
            slowFrames << "frame " << gfx.frameNumber << ": " << std::chrono::duration<double, std::milli>(phase[phases - 1] - phase[0]).count() << " ms:";
            for (int p = 1; p < phases; p++) slowFrames << " " << std::chrono::duration<double, std::milli>(phase[p] - phase[p - 1]).count() << "/" << (cycles[p] - cycles[p - 1]) / 1000000ull << "M";
            slowFrames << "\n" << std::flush;
        }

        // Handle window resize events
        if (Windows::GetWindowEvent() == Windows::EWindowEvent::RESIZE)
        {
            // Get the new back buffer dimensions from GLFW
            int width, height;
            glfwGetFramebufferSize(gfx.window, &width, &height);

            // Wait for the window to have valid dimensions
            while (width == 0 || height == 0)
            {
                glfwGetFramebufferSize(gfx.window, &width, &height);
                glfwWaitEvents();
            }

            // Resize all screen-space buffers
            if (!Graphics::ResizeBegin(gfx, gfxResources, width, height, log)) { log << "\nMain loop: Graphics::ResizeBegin failed" << DeviceRemovedReason(gfx); break; }             // Back buffers and GBuffer textures
            if (!Graphics::PathTracing::Resize(gfx, gfxResources, pt, log)) { log << "\nMain loop: Graphics::PathTracing::Resize failed" << DeviceRemovedReason(gfx); break; }                // PT Output and Accumulation
            if (!Graphics::GBuffer::Resize(gfx, gfxResources, gbuffer, log)) { log << "\nMain loop: Graphics::GBuffer::Resize failed" << DeviceRemovedReason(gfx); break; }               // GBuffer
            if (!Graphics::DDGI::Resize(gfx, gfxResources, ddgi, log)) { log << "\nMain loop: Graphics::DDGI::Resize failed" << DeviceRemovedReason(gfx); break; }                     // DDGI
            if (!Graphics::DDGI::Visualizations::Resize(gfx, gfxResources, ddgiVis, log)) { log << "\nMain loop: Graphics::DDGI::Visualizations::Resize failed" << DeviceRemovedReason(gfx); break; }  // DDGI Visualizations
            if (!Graphics::RTAO::Resize(gfx, gfxResources, rtao, log)) { log << "\nMain loop: Graphics::RTAO::Resize failed" << DeviceRemovedReason(gfx); break; }                     // RTAO Raw and Output textures
            if (!Graphics::Composite::Resize(gfx, gfxResources, composite, log)) { log << "\nMain loop: Graphics::Composite::Resize failed" << DeviceRemovedReason(gfx); break; }           // Composite
            if (!Graphics::ResizeEnd(gfx)) { log << "\nMain loop: Graphics::ResizeEnd failed" << DeviceRemovedReason(gfx); break; }
            Windows::ResetWindowEvent();
        }

        // Fullscreen transition
        if (input.event == Inputs::EInputEvent::FULLSCREEN_CHANGE || gfx.fullscreenChanged)
        {
            Graphics::ToggleFullscreen(gfx);
            input.event = Inputs::EInputEvent::NONE;
        }

        // Image Capture (user triggered)
        // RTXGI_SCREENSHOT_FRAME=<n> in the environment: save a screenshot at that frame (for unattended comparisons)
        {
            // RTXGI_TOGGLE_CASCADES=<n>: switch between the DDGI cascades and the configured volumes at frame n (testing)
            static const char* toggle = std::getenv("RTXGI_TOGGLE_CASCADES");
            if (toggle && gfx.frameNumber == static_cast<uint32_t>(std::atoi(toggle))) { config.ddgi.cascadesEnabled = !config.ddgi.cascadesEnabled; config.ddgi.rebuild = true; }
            // RTXGI_REBUILD_DDGI=<n>: recreate DDGI at frame n, nothing else changed (testing)
            static const char* rebuildAt = std::getenv("RTXGI_REBUILD_DDGI");
            if (rebuildAt && gfx.frameNumber == static_cast<uint32_t>(std::atoi(rebuildAt))) config.ddgi.rebuild = true;
            // RTXGI_TOGGLE_GATHER=<n>: the UI's Min/Max Depth Upscale switched at frame n (testing)
            static const char* toggleGather = std::getenv("RTXGI_TOGGLE_GATHER");
            if (toggleGather && gfx.frameNumber == static_cast<uint32_t>(std::atoi(toggleGather))) { config.ddgi.gatherBlock = !config.ddgi.gatherBlock; config.ddgi.reload = true; }
        #if defined(API_D3D12)
            // RTXGI_TOGGLE_VOXELS=<n>: switch the software probe rays between the BVH and the voxels at frame n, as the UI's
            // Probe Ray Geometry combo (testing)
            static const char* toggleVoxels = std::getenv("RTXGI_TOGGLE_VOXELS");
            if (toggleVoxels && gfx.frameNumber == static_cast<uint32_t>(std::atoi(toggleVoxels)))
            {
                gfx.softwareVoxels = !gfx.softwareVoxels;
                if (gfx.softwareVoxels) { gfx.softwareProxy = true; gfx.softwareClusters = true; }
                config.ddgi.acRayMode = 0; // (Fibonacci, turned at each trace: better than Segments on both)
                config.ddgi.rebuild = true;
            }
        #endif
            // RTXGI_RT_VIEW=<n>: the ray tracing debug view, as the UI's combo (testing)
            static const char* rtView = std::getenv("RTXGI_RT_VIEW");
            if (rtView && gfx.frameNumber == 2) gfx.rtDebugView = std::atoi(rtView);
            // RTXGI_CLUSTER_ERROR="<frame> <error>": set the cluster LOD error at that frame, as the UI slider does (testing)
            static const char* clusterErrorAt = std::getenv("RTXGI_CLUSTER_ERROR");
            if (clusterErrorAt)
            {
                unsigned frame = 0; float error = 0.f;
                if (sscanf(clusterErrorAt, "%u %f", &frame, &error) == 2 && gfx.frameNumber == frame) gfx.clusterError = error;
            }
            seqIndex = -1;
            static const char* shotFrame = std::getenv("RTXGI_SCREENSHOT_FRAME");
            if (shotFrame && gfx.frameNumber == static_cast<uint32_t>(std::atoi(shotFrame))) input.event = Inputs::EInputEvent::SCREENSHOT;
            // RTXGI_SCREENSHOT_AB=<n>: an A/B within one run: a screenshot at n (kept as R-BackBuffer-A.png), then the
            // proxy toggled, and another 600 frames later
            // RTXGI_SCREENSHOT_SEQ="<first> <step> <count>": screenshots kept as R-BackBuffer-<i>.png (renamed as soon as
            // written, below, so a step of 1 keeps every frame)
            // RTXGI_SAVE_IMAGES=<frame>: the intermediate images (G-buffer, DDGI volume textures) written at that frame, as F2
            static const char* saveImagesAt = std::getenv("RTXGI_SAVE_IMAGES");
            if (saveImagesAt && static_cast<int>(gfx.frameNumber) == std::atoi(saveImagesAt)) input.event = Inputs::EInputEvent::SAVE_IMAGES;
            static const char* seq = std::getenv("RTXGI_SCREENSHOT_SEQ");
            if (seq)
            {
                // (several runs, comma separated, numbered on from each other: "500 1 30,552 8 40")
                const int f = static_cast<int>(gfx.frameNumber);
                int base = 0;
                for (const char* p = seq; p && *p; )
                {
                    int first = 0, step = 1, count = 0;
                    if (sscanf(p, "%d %d %d", &first, &step, &count) != 3) break;
                    step = (std::max)(step, 1);
                    if (f >= first && (f - first) % step == 0 && (f - first) / step < count)
                    {
                        input.event = Inputs::EInputEvent::SCREENSHOT;
                        seqIndex = base + (f - first) / step;
                        break;
                    }
                    base += count;
                    p = strchr(p, ',');
                    if (p) p++;
                }
            }
            static const char* abFrame = std::getenv("RTXGI_SCREENSHOT_AB");
            if (abFrame)
            {
                const uint32_t n = static_cast<uint32_t>(std::atoi(abFrame));
                if (gfx.frameNumber == n || gfx.frameNumber == n + 600) input.event = Inputs::EInputEvent::SCREENSHOT;
                if (gfx.frameNumber == n + 2)
                {
                    const std::string dir = config.scene.screenshotPath;
                    std::rename((dir + "/R-BackBuffer.png").c_str(), (dir + "/R-BackBuffer-A.png").c_str());
                    gfx.softwareProxy = !gfx.softwareProxy;
                }
            }
        }
        if (input.event == Inputs::EInputEvent::SAVE_IMAGES || input.event == Inputs::EInputEvent::SCREENSHOT)
        {
            StoreImages(input.event, config, gfx, gfxResources, rtao, ddgi);
        }
        if (seqIndex >= 0)
        {
            const std::string dir = config.scene.screenshotPath;
            std::remove((dir + "/R-BackBuffer-" + std::to_string(seqIndex) + ".png").c_str());
            std::rename((dir + "/R-BackBuffer.png").c_str(), (dir + "/R-BackBuffer-" + std::to_string(seqIndex) + ".png").c_str());
            seqIndex = -1;
        }

        // The slowest frame since the log's last line
        static double frameWindowMaxMs = 0.0;
        static std::vector<double> frameWindowMs; // every frame's time since the log's last line
        {
            static auto lastFrame = std::chrono::high_resolution_clock::now();
            const auto now = std::chrono::high_resolution_clock::now();
            frameWindowMaxMs = (std::max)(frameWindowMaxMs, std::chrono::duration<double, std::milli>(now - lastFrame).count());
            frameWindowMs.push_back(std::chrono::duration<double, std::milli>(now - lastFrame).count());
            lastFrame = now;
        }
        // GPU timestamp stats (the frame before this one's), summed over the 100-frame window for the log
        static std::vector<double> gpuWindowSum;
        static uint32_t gpuWindowCount = 0;
        gpuWindowSum.resize(perf.gpuTimes.size(), 0.0);
        for (size_t s = 0; s < perf.gpuTimes.size(); s++) gpuWindowSum[s] += perf.gpuTimes[s] ? perf.gpuTimes[s]->elapsed : 0.0;
        gpuWindowCount++;

        // RTXGI_LOG_FIRST_FRAMES=N: each of the first N frames' GPU times on a line of its own (the load frames' spikes)
        static const int logFirst = std::getenv("RTXGI_LOG_FIRST_FRAMES") ? std::atoi(std::getenv("RTXGI_LOG_FIRST_FRAMES")) : 0;
        if (static_cast<int>(gfx.frameCounter) <= logFirst)
        {
            log << "\nFirst frame " << gfx.frameCounter << ": GPU ms";
            for (size_t s = 0; s < perf.gpuTimes.size(); s++)
                if (perf.gpuTimes[s] && perf.gpuTimes[s]->elapsed > 0.5) log << " [" << perf.gpuTimes[s]->name << "=" << perf.gpuTimes[s]->elapsed << "]";
            log << std::flush;
        }

        // The frame time, in the log every 100 frames (the UI's average), for comparing runs without the window
        if (gfx.frameCounter % 100 == 0)
        {
            log << "\nFrame " << gfx.frameCounter << ": " << 1000.f / ImGui::GetIO().Framerate << " ms/frame";
            { const Scenes::Camera& cam = scene.cameras[scene.activeCamera]; log << ", camera " << scene.activeCamera << " at " << cam.data.position.x << " " << cam.data.position.y << " " << cam.data.position.z << " yaw " << cam.yaw << " pitch " << cam.pitch; }
            log << ", GPU ms";
            for (size_t s = 0; s < perf.gpuTimes.size(); s++)
            {
                if (!perf.gpuTimes[s]) continue;
                std::string n = perf.gpuTimes[s]->name;
                n.erase(0, n.find_first_not_of(' '));
                log << " [" << n << "=" << gpuWindowSum[s] / (std::max)(gpuWindowCount, 1u) << "]";
                gpuWindowSum[s] = 0.0;
            }
            gpuWindowCount = 0;
            if (gfxResources.swRayStatsWindow[5] > 0)
            {
                // RTXGI_SW_STATS: the probe trace's work, per frame and per trace (probe and shadow rays)
                const uint64_t* w = gfxResources.swRayStatsWindow;
                const double frames = static_cast<double>(w[5]), traces = static_cast<double>((std::max)(w[0], 1ull));
                log << ", SW stats per frame: " << gfxResources.swRayStatsRays / frames << " probe rays, " << w[0] / frames << " traces; per trace: "
                    << w[1] / traces << " nodes, " << w[2] / traces << " triangles, " << w[3] / traces << " BVH entries, " << w[4] / traces << " top level nodes";
                for (int k = 0; k < 6; k++) gfxResources.swRayStatsWindow[k] = 0;
                gfxResources.swRayStatsRays = 0;
            }
            if (gfxResources.swSrcWindow[7] > 0)
            {
                // RTXGI_SRC=1: split radiance cascades' probes (SplitRC.hlsl), per frame
                const uint64_t* w = gfxResources.swSrcWindow;
                log << ", SRC live probes per cascade:";
                for (int k = 1; k < 7; k++) if (w[k] > 0) log << " " << w[k] / w[7];
                log << ", failed inserts " << w[0] / w[7];
                for (int k = 0; k < 8; k++) gfxResources.swSrcWindow[k] = 0;
            }
            if (gfxResources.swC0Window[19] > 0)
            {
                // RTXGI_SW_C0_TEST=3 (7: and the triangles): cascade 0's rays, sweep against march (ProbeTraceRGS.hlsl's C0Compare)
                const uint64_t* w = gfxResources.swC0Window;
                const double rays = static_cast<double>((std::max)(w[0], 1ull));
                log << ", C0 rays per frame: " << w[0] / w[19] << ", both miss " << 100.0 * w[1] / rays << "%, agree " << 100.0 * w[2] / rays
                    << "%, sweep only " << 100.0 * w[3] / rays << "%, march only " << 100.0 * w[4] / rays << "%, sweep nearer " << 100.0 * w[5] / rays << "%, sweep farther " << 100.0 * w[6] / rays << "%";
                if (w[8] > 0)
                {
                    const double hits = static_cast<double>(w[8]), apart = static_cast<double>((std::max)(w[11] + w[12], 1ull));
                    log << "; vs triangles (" << 100.0 * hits / rays << "% hit): mean error sweep " << w[9] / hits / 4.0 << " march " << w[10] / hits / 4.0
                        << " voxels, within a voxel sweep " << 100.0 * w[17] / hits << "% march " << 100.0 * w[18] / hits << "%, where apart closer sweep "
                        << 100.0 * w[11] / apart << "% march " << 100.0 * w[12] / apart << "%, false hit sweep " << 100.0 * w[13] / rays << "% march "
                        << 100.0 * w[14] / rays << "%, missed hit sweep " << 100.0 * w[15] / hits << "% march " << 100.0 * w[16] / hits << "%";
                }
                for (int k = 0; k < 20; k++) gfxResources.swC0Window[k] = 0;
            }
            // Frame times over the window, every path (hardware included, for comparison)
            if (frameWindowMs.size() >= 10)
            {
                // (the frame that wrote the log's last line is the first here, and the slowest in most windows)
                std::vector<double> sorted(frameWindowMs.begin() + 1, frameWindowMs.end());
                std::sort(sorted.begin(), sorted.end());
                log << ", frames p50 " << sorted[sorted.size() / 2] << " p95 " << sorted[sorted.size() * 95 / 100] << " p99 " << sorted[sorted.size() * 99 / 100] << " max " << sorted.back() << " ms";
            }
            if (gfx.softwareRT && gfx.softwareClusters)
            {
                log << ", cluster LOD cut of " << gfxResources.swClusterLeaves << " clusters, " << gfxResources.swClusterFlatTris << " tris in " << gfxResources.swClusterCells.size() << " cells (last snapshot: " << gfxResources.swClusterCellsBuilt << " rebuilt, " << gfxResources.swClusterFlatMs << " ms)";
                log << ", window: " << gfxResources.swClusterWinSnapshots << " snapshots, " << gfxResources.swClusterWinCells << " cells rebuilt, slowest " << gfxResources.swClusterWinMaxMs << " ms, "
                    << gfxResources.swClusterWinBytes / 1024 << " KiB copied, slowest apply " << gfxResources.swClusterWinApplyMaxMs << " ms, slowest frame " << frameWindowMaxMs << " ms";
                if (gfxResources.swFrameCpuCount > 1)
                    log << ", frame thread mean " << gfxResources.swFrameCpuSumMs / gfxResources.swFrameCpuCount << " max " << gfxResources.swFrameCpuMaxMs << " ms";
                gfxResources.swFrameCpuMaxMs = gfxResources.swFrameCpuSumMs = 0.0; gfxResources.swFrameCpuCount = 0;
                if (gfxResources.swClusterWinFailed) log << ", " << gfxResources.swClusterWinFailed << " cell builds found NO ROOM";
                gfxResources.swClusterWinFailed = 0;
                if (gfxResources.swInstOmitted) log << ", " << gfxResources.swInstOmitted << " instances OMITTED (past the top level's capacity)";
                if (gfxResources.swLiveOmitted) log << ", " << gfxResources.swLiveOmitted << " references OMITTED (past the live words' capacity)";
                gfxResources.swInstOmitted = 0;
                if (gfxResources.swClusterWinDeferred) log << ", up to " << gfxResources.swClusterWinDeferred << " cells waiting";
                gfxResources.swClusterWinDeferred = 0;
                if (gfxResources.swClusterDropped) log << ", " << gfxResources.swClusterDropped << " top level entries DROPPED";
                gfxResources.swClusterWinSnapshots = gfxResources.swClusterWinCells = 0; gfxResources.swClusterWinBytes = 0;
                gfxResources.swClusterWinMaxMs = gfxResources.swClusterWinApplyMaxMs = 0.0;
            }
            if (gfx.softwareRT && gfx.softwareVoxels) { log << ", voxel clipmap: " << gfxResources.swVoxelBuilds << " level builds"; gfxResources.swVoxelBuilds = 0; }
            frameWindowMaxMs = 0.0;
            frameWindowMs.clear();
            if (gfx.softwareRT && gfx.instCount) log << ", " << gfx.instCount << " instances (" << gfx.instCulled << " culled), top level " << gfx.instTopMs << " ms, static build " << gfx.instStaticMs << " ms";
            if (config.ddgi.acProbeUpdates) log << ", AC probes: " << ddgi.acCounts[0] << " new, " << ddgi.acCounts[1] << " traced (" << ddgi.acDynamic << " near moving objects), " << ddgi.acCounts[2] << " relit";
            #if defined(API_D3D12)
            if (config.ddgi.acProbeUpdates && config.ddgi.acRaysPerFrame > 0) log << ", rays per probe trace " << ddgi.acRpfK << " (budget " << config.ddgi.acRayBudget << ")";
            #endif
            if (config.ddgi.acProbeUpdates) { log << " (" << ddgi.acNewWindow << " new probe traces since the last line, " << ddgi.worldChanges << " world changes)"; ddgi.acNewWindow = 0; }
            if (ddgi.insideOn && ddgi.insideFrames) { log << ", probes inside moving objects (finest volume): " << (double)ddgi.insideActive / ddgi.insideFrames << " active and " << (double)ddgi.insideInactive / ddgi.insideFrames << " inactive a frame, at most " << ddgi.insideActiveMax << " active; a frame " << (double)ddgi.insideMoved / ddgi.insideFrames << " moved, " << (double)ddgi.insideReversed / ddgi.insideFrames << " moved back, " << (double)ddgi.insideFlipped / ddgi.insideFrames << " changed state"; log << "; all probes: " << (double)ddgi.allInactive / ddgi.insideFrames << " inactive, mean relocation " << ddgi.allOffset / ddgi.insideFrames / 2048.0 << " m"; ddgi.allInactive = 0; ddgi.allOffset = 0.0; ddgi.insideMoved = ddgi.insideReversed = ddgi.insideFlipped = 0; ddgi.insideFrames = ddgi.insideActive = ddgi.insideInactive = 0; ddgi.insideActiveMax = 0; }
            log << std::flush;
        }

    #ifdef GFX_PERF_INSTRUMENTATION
        if (config.app.benchmarkRunning)
        {
            if (Benchmark::UpdateBenchmark(benchmarkRun, perf, config, gfx, log))
            {
                // Store intermediate images when the benchmark ends
                Inputs::EInputEvent e = Inputs::EInputEvent::SCREENSHOT;
                StoreImages(e, config, gfx, gfxResources, rtao, ddgi);

                e = Inputs::EInputEvent::SAVE_IMAGES;
                StoreImages(e, config, gfx, gfxResources, rtao, ddgi);
            }
        }
    #endif
    }

    Graphics::WaitForGPU(gfx);

    CPU_TIMESTAMP_BEGIN(&startupShutdown);

    log << "Shutting down and cleaning up...\n";

    perf.Cleanup();

    Graphics::UI::Cleanup();
    Graphics::Composite::Cleanup(gfx, composite);
    Graphics::RTAO::Cleanup(gfx, rtao);
    Graphics::DDGI::Visualizations::Cleanup(gfx, ddgiVis);
    Graphics::DDGI::Cleanup(gfx, ddgi);
    Graphics::GBuffer::Cleanup(gfx, gbuffer);
    Graphics::PathTracing::Cleanup(gfx, pt);
    Graphics::Cleanup(gfx, gfxResources);

#ifdef GPU_COMPRESSION
    Textures::Cleanup();
#endif

    Windows::Close(gfx.window);

    CPU_TIMESTAMP_END(&startupShutdown);
    log << "Shutdown complete in " << startupShutdown.elapsed << " milliseconds\n";

    log << "Done.\n";
    log.close();

    return EXIT_SUCCESS;
}

/**
 * Test Harness entry point.
 */
#if defined(_WIN32) || defined(WIN32)
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow)
{
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);

#if _DEBUG
    // Set CRT flags to automatically check for memory leaks at program termination
    int flags = _CrtSetDbgFlag(_CRTDBG_REPORT_FLAG);
    flags = (flags & 0x0000FFFF) | _CRTDBG_LEAK_CHECK_DF;
    _CrtSetDbgFlag(flags);
#endif

    // Convert command line arguments to vector
    char arg[256];
    std::vector<std::string> arguments;
    for(int i = 1; i < __argc; i++)
    {
        size_t len;
        size_t max = wcslen(__wargv[i]) + 1;
        memset(&arg, 0, 256);
        wcstombs_s(&len, arg, max, __wargv[i], max);
        arguments.push_back(std::string(arg));
    }

#elif __linux__
int main(int argc, char* argv[])
{
#if _DEBUG
    // TODO: Set flags to automatically check for memory leaks at program termination
#endif

    // Add command line arguments to vector
    std::vector<std::string> arguments;
    for(int i = 1; i < argc; i++)
    {
        arguments.push_back(std::string(argv[i]));
    }

#else
    #pragma message("Platform not supported!")
#endif

    // Run the application
    int result = Run(arguments);

    // If an error occurred, spawn a message box
    if (result != EXIT_SUCCESS)
    {
        std::string msg = "An error occurred. See log.txt for details.";
        Graphics::UI::MessageBox(msg);
    }

    return EXIT_SUCCESS;
}

