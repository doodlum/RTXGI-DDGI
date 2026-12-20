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
    log << "done.\n";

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

        // Wait for the previous frame's GPU work to complete
        CPU_TIMESTAMP_BEGIN(waitStat);
        if (!Graphics::WaitForPrevGPUFrame(gfx)) { log << "GPU took too long to complete, device removed!"; break; }
        CPU_TIMESTAMP_ENDANDRESOLVE(waitStat);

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
        CPU_TIMESTAMP_BEGIN(updateStat);
        Graphics::Update(gfx, gfxResources, config, scene);
        CPU_TIMESTAMP_ENDANDRESOLVE(updateStat);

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

            // RTXGI: DDGI
            {
                const auto& camera = scene.GetActiveCamera().data.position;
                config.ddgi.cascadeAnchor = { camera.x, camera.y, camera.z };
                // RTXGI_ANCHOR_SWAY=<frames>: the cascades' anchor sways +-6 m along x over that period, the view still
                // (for testing how the cascades take scrolling)
                static const char* sway = std::getenv("RTXGI_ANCHOR_SWAY");
                if (sway && std::atoi(sway) > 0) config.ddgi.cascadeAnchor.x += 6.f * std::sin(6.2831853f * gfx.frameNumber / std::atoi(sway));
            }
            Graphics::DDGI::Update(gfx, gfxResources, ddgi, config);
            Graphics::DDGI::Execute(gfx, gfxResources, ddgi);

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

        // Present
        CPU_TIMESTAMP_BEGIN(presentStat);
        if (!Graphics::Present(gfx)) continue;
        CPU_TIMESTAMP_ENDANDRESOLVE(presentStat);
        CPU_TIMESTAMP_ENDANDRESOLVE(frameStat); // end of frame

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
            // RTXGI_TOGGLE_UNBIASED=<n>: flip unbiased probe blending at frame n, as the UI checkbox does (testing)
            static const char* toggleUnbiased = std::getenv("RTXGI_TOGGLE_UNBIASED");
            if (toggleUnbiased && gfx.frameNumber == static_cast<uint32_t>(std::atoi(toggleUnbiased)))
            {
                for (auto* list : { &config.ddgi.volumes, &config.ddgi.configuredVolumes })
                    for (Configs::DDGIVolume& v : *list) v.unbiasedBlend = !v.unbiasedBlend;
                config.ddgi.rebuild = true;
            }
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
            static const char* shotFrame = std::getenv("RTXGI_SCREENSHOT_FRAME");
            if (shotFrame && gfx.frameNumber == static_cast<uint32_t>(std::atoi(shotFrame))) input.event = Inputs::EInputEvent::SCREENSHOT;
            // RTXGI_SCREENSHOT_AB=<n>: an A/B within one run: a screenshot at n (kept as R-BackBuffer-A.png), then the
            // proxy toggled, and another 600 frames later
            // RTXGI_SCREENSHOT_SEQ="<first> <step> <count>": screenshots kept as R-BackBuffer-<i>.png
            static const char* seq = std::getenv("RTXGI_SCREENSHOT_SEQ");
            if (seq)
            {
                int first = 0, step = 1, count = 0;
                sscanf(seq, "%d %d %d", &first, &step, &count);
                const int f = static_cast<int>(gfx.frameNumber);
                if (f >= first && (f - first) % step == 0 && (f - first) / step < count) input.event = Inputs::EInputEvent::SCREENSHOT;
                if (f > first + 1 && (f - first - 2) % step == 0 && (f - first - 2) / step < count)
                {
                    const std::string dir = config.scene.screenshotPath;
                    std::rename((dir + "/R-BackBuffer.png").c_str(), (dir + "/R-BackBuffer-" + std::to_string((f - first - 2) / step) + ".png").c_str());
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

        // The frame time, in the log every 100 frames (the UI's average), for comparing runs without the window
        if (gfx.frameCounter % 100 == 0)
        {
            log << "\nFrame " << gfx.frameCounter << ": " << 1000.f / ImGui::GetIO().Framerate << " ms/frame";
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
            if (gfx.softwareRT && gfx.softwareClusters)
            {
                log << ", cluster LOD cut of " << gfxResources.swClusterLeaves << " clusters, " << gfxResources.swClusterFlatTris << " tris in " << gfxResources.swClusterCells.size() << " cells (last snapshot: " << gfxResources.swClusterCellsBuilt << " rebuilt, " << gfxResources.swClusterFlatMs << " ms)";
                log << ", window: " << gfxResources.swClusterWinSnapshots << " snapshots, " << gfxResources.swClusterWinCells << " cells rebuilt, slowest " << gfxResources.swClusterWinMaxMs << " ms, "
                    << gfxResources.swClusterWinBytes / 1024 << " KiB copied, slowest apply " << gfxResources.swClusterWinApplyMaxMs << " ms, slowest frame " << frameWindowMaxMs << " ms";
                if (frameWindowMs.size() >= 10)
                {
                    // (the frame that wrote the log's last line is the first here, and the slowest in most windows)
                    std::vector<double> sorted(frameWindowMs.begin() + 1, frameWindowMs.end());
                    std::sort(sorted.begin(), sorted.end());
                    log << ", frames p50 " << sorted[sorted.size() / 2] << " p95 " << sorted[sorted.size() * 95 / 100] << " p99 " << sorted[sorted.size() * 99 / 100] << " max " << sorted.back() << " ms";
                }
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
            frameWindowMaxMs = 0.0;
            frameWindowMs.clear();
            if (gfx.softwareRT && gfx.instCount) log << ", " << gfx.instCount << " instances (" << gfx.instCulled << " culled), top level " << gfx.instTopMs << " ms, static build " << gfx.instStaticMs << " ms";
            if (config.ddgi.acProbeUpdates) log << ", AC probes: " << ddgi.acCounts[0] << " new, " << ddgi.acCounts[1] << " traced, " << ddgi.acCounts[2] << " relit";
            if (config.ddgi.acProbeUpdates) { log << " (" << ddgi.acNewWindow << " new probe traces since the last line, " << ddgi.worldChanges << " world changes)"; ddgi.acNewWindow = 0; }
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

