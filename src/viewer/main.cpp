// fvm_viewer - standalone OSG GL 4.6 host for the GPU-driven FVM renderer.
//
// The viewer owns its frame loop so that clear / cull / draw / swap ordering is
// explicit. OSG is used for context creation, window events and GLExtensions;
// matrix math goes through glm (see viewer_common.h); the HUD is Dear ImGui
// (Win32 + OpenGL3 backends hooked into the OSG-created window).
//
// Usage:
//   fvm_viewer <model.fvm> [--benchmark <seconds>] [--all-tiles] [--no-frustum]
//             [--pick-test] [--pick-xy <x> <y>] [--validate]
//             [--orbit-distance-scale <f>] [--gpu-hiz|--no-hiz]
//             [--profile-log <path.csv>]
//             [--no-backface] [--target-fps <fps>|--no-target-fps]
//             [--switch-to <model> --after <seconds>]   (headless HUD-click test)
//
// Controls:
//   LMB press  set the orbit centre at the pressed point (view unchanged;
//              the depth under the cursor becomes the rotation centre)
//   LMB drag   orbit around that centre
//   LMB click  press+release without movement = pick + highlight + properties
//   MMB drag   pan (content follows cursor)
//   wheel      zoom toward/away from the cursor (the point under the mouse
//              stays put on screen; the view direction never changes)
//   F          refocus on the loaded model's bounds center (default distance)
//   H          hide selected instance
//   R          restore all instances
//   P          print selected instance properties
//   ESC        quit
//
// HUD:
//   Right-top "Statistics" panel (UE-style): FPS, frame time, game (CPU) time,
//   draw calls, triangles, cull counters, GL memory, RSS.
//   Left "Load model" panel: pick an .fvm (mmap-loaded directly) or an .fbx
//   (converted with fbx2fvm.exe in a child process, then loaded).

#include "budget_controller.h"
#include "cli_options.h"
#include "feature_bus.h"
#include "features.h"
#include "fvm_format.h"
#include "model_stats.h"
#include "viewer_app.h"
#include "viewer_util.h"
#include "pipeline.h"
#include "profile.h"
#include "signals.h"
#include "telemetry.h"
#include "viewer_common.h"

#include <osg/GraphicsContext>
#include <osg/Timer>
#include <osgGA/EventQueue>
#include <osgGA/GUIEventAdapter>
#include <osgViewer/GraphicsWindow>
#include <osgViewer/api/Win32/GraphicsWindowWin32>

#include <windows.h>
#include <conio.h>
#include <psapi.h>

#include <algorithm>
#include <functional>
#include <cctype>
#include <map>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

#include "imgui_host.h"

// Hybrid (Optimus/PowerXpress) laptops default to the integrated GPU for
// ordinary EXEs. These exported symbols are the documented way to ask the
// NVIDIA/AMD driver to prefer the discrete GPU (e.g. GeForce MX550) for this
// process. Print GL_RENDERER at startup so the choice is verifiable.
// NOTE: keep these in the executable TU - a dllexport inside a static library
// is dropped unless some other symbol pulls the object in.
extern "C" {
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 0x00000001;
}

namespace {

// Navisworks-style box fit: the distance at which the model AABB fills the
// viewport. The old bounding-sphere heuristic (radius * 2.5) over-frames
// elongated buildings - the 298 m HITOS hall rendered as a 45-px sliver and
// a center-screen pick hit the background. Fitting each axis against its
// matching half-FOV keeps the model as large as the frustum allows.
// fitViewDistance / pick unprojection live in viewer_math.cpp (shared with
// fbx_viewer); the camera state machine is OrbitCamera in viewer_common.h.

} // namespace

// Lifecycle split of the old single main(): assets, startup model, window/GL
// context, HUD, pipeline and frame-loop wiring each own a method, with
// initialize() as the ordered dispatcher (run() is the frame loop below).

void viewer::ViewerApp::locateAssetsAndDirs()
{
    // Absolute path of the executable dir; models are scanned relative to the
    // executable location, so nothing depends on the current working
    // directory. Asset root candidates cover every output layout: bin/
    // (shipped runtime, exe two levels below the repo root is one level
    // above it), build/Release (in-tree run), and a portable exeDir/assets.
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    exeDir = std::filesystem::path(exePath).parent_path().string();
    {
        const std::filesystem::path exe = std::filesystem::path(exeDir);
        const std::string candidates[] = {
            (exe / ".." / "assets").lexically_normal().string(),
            (exe / ".." / ".." / "assets").lexically_normal().string(),
            (exe / "assets").lexically_normal().string(),
        };
        for (const std::string& c : candidates)
            if (std::filesystem::exists(c)) { repoAssets = c; break; }
        if (repoAssets.empty())
            repoAssets = candidates[0];
        std::printf("[fvm_viewer] assets root: %s\n", repoAssets.c_str());
    }
}

int viewer::ViewerApp::loadStartupModel()
{

    // Synchronous FBX->FVM conversion via fbx2fvm.exe, shared by the CLI
    // input path and the auto-pick loop (the HUD panel runs the same converter
    // as an async job). The child runs with cwd = exeDir, so inputs must be
    // absolute. Returns the converted path, or empty on failure.

    // No positional model argument (double click on the exe, or flags only):
    // start with an empty scene and let the user choose from the Files panel
    // (FVM list first, FBX sources converted on demand). Nothing auto-loads.

    // A command-line .fbx is converted first, mirroring what the HUD file
    // panel does with its background job - dragging an FBX onto the exe
    // therefore works end to end instead of failing the FVM header check.
    if (_stricmp(std::filesystem::path(modelPath).extension().string().c_str(), ".fbx") == 0)
    {
        std::printf("[fvm_viewer] input is FBX, converting with fbx2fvm...\n");
        const std::string absInput = std::filesystem::absolute(modelPath).lexically_normal().string();
        const std::string converted = convertFbx(absInput);
        if (converted.empty())
        {
            pauseIfInteractive();
            return 2;
        }
        modelPath = converted;
    }

    // Memory-mapped load: the model stays in the page cache and the GPU
    // buffers are filled straight from the mapped bytes. With no model
    // argument the viewer starts empty and the Files panel drives the first
    // load (see loadModel below, which rebuilds everything lazily).
    const auto tLoad0 = std::chrono::high_resolution_clock::now();
    if (!modelPath.empty() && !model.open(modelPath, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] load failed: %s\n", errorText.c_str());
        pauseIfInteractive();
        return 2;
    }
    if (model.instanceCount() == 0)
    {
        std::printf("[fvm_viewer] started without a model - pick one in the Files panel\n");
        // --switch-to is allowed to start empty: the deferred load below
        // supplies the model from inside the frame loop.
        if ((benchmarkSeconds > 0.0 || benchmarkFrames > 0 || validate || pickTest) && switchToPath.empty())
        {
            std::fprintf(stderr, "[fvm_viewer] --benchmark/--validate/--pick-test need a model argument\n");
            pauseIfInteractive();
            return 2;
        }
    }
    const double loadMs = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - tLoad0).count();
    if (model.instanceCount() > 0)
        std::printf("[fvm_viewer] mmap loaded: geometries=%zu instances=%zu properties=%zu "
                    "file=%.1f MB in %.1f ms\n",
                    model.geometryCount(), model.instanceCount(), model.propertyCount(),
                    model.fileSize() / (1024.0 * 1024.0), loadMs);

    return 0;
}

int viewer::ViewerApp::createWindowAndGlContext()
{

    // --offscreen: pbuffer context, no visible window (CI / background tests).
    // GL 4.6 core context; the field set is shared with fbx_viewer.
    auto traits = viewer::makeViewerTraits(width, height, offscreen);
    // Multisample antialiasing (roadmap P0): request a multisampled default
    // framebuffer; the driver resolves it on swap, so no resolve pass is
    // needed in the frame loop. The driver may silently grant fewer samples
    // (or none) - the actual count is queried after realize().
    if (taaEnabled && features.is(viewer::Feature::Msaa)) {
        std::printf("[fvm_viewer] TAA enabled: MSAA disabled (priority TAA)\n");
        features.set(viewer::Feature::Msaa, false);
    }
    if (features.is(viewer::Feature::Msaa))
        traits->samples = features.msaaSamples;

    gc =
        osg::GraphicsContext::createGraphicsContext(traits.get());
    if (!gc.valid())
    {
        std::fprintf(stderr, "[fvm_viewer] failed to create OpenGL 4.6 context\n");
        pauseIfInteractive();
        return 3;
    }
    gc->realize();
    gc->makeCurrent();
    if (!gc->getState())
    {
        pauseIfInteractive();
        return 4;
    }
    osg::RenderInfo ri(gc->getState(), nullptr);
    g = gpu::gl(ri);
    if (!g || !g->glMultiDrawElementsIndirect || !g->glDispatchCompute)
    {
        std::fprintf(stderr, "[fvm_viewer] GL 4.6 entry points unavailable\n");
        pauseIfInteractive();
        return 4;
    }
    std::printf("[fvm_viewer] GL: %s\n",
                reinterpret_cast<const char*>(::glGetString(GL_VERSION)));
    std::printf("[fvm_viewer] GPU: vendor=%s renderer=%s\n",
                reinterpret_cast<const char*>(::glGetString(GL_VENDOR)),
                reinterpret_cast<const char*>(::glGetString(GL_RENDERER)));

    return 0;
}

int viewer::ViewerApp::checkMultisampleAndWarmShaders()
{
    // Multisample antialiasing (roadmap P0, round 34). The window may have
    // been created with N samples; query what the driver actually granted.
    // The depth-dependent subsystems are single-sample by contract:
    //   Hi-Z  - blits the default framebuffer's depth into the pyramid;
    //   FrameHash - glReadPixels of multisampled depth is not comparable.
    // Rather than silently degrade, both are switched off with a message when
    // MSAA is really active (the flags stay usable without --msaa).
    ::glGetIntegerv(GL_SAMPLES, &grantedSamples);
    if (features.is(viewer::Feature::Msaa))
    {
        if (grantedSamples <= 1)
            std::printf("[fvm_viewer] MSAA: requested %d samples, driver granted none\n",
                        features.msaaSamples);
        else
            std::printf("[fvm_viewer] MSAA: %d samples\n", grantedSamples);
        if (grantedSamples > 1 && features.is(viewer::Feature::HizOcclusion))
        {
            // The GL 4.6 depth-resolve blit is technically allowed (measured
            // working, same depth range), but the resolved sample is
            // implementation-defined: with MSAA on, the tile test culled one
            // tile more than the single-sample path on stress_310k. A
            // non-conservative max-depth pyramid can hide visible geometry,
            // which is exactly the class of bug round 20 fixed, so Hi-Z stays
            // single-sample until a controlled resolve lands.
            features.set(viewer::Feature::HizOcclusion, false);
            std::printf("[fvm_viewer] MSAA: Hi-Z disabled (resolved depth is not conservative)\n");
        }
        if (grantedSamples > 1 && features.is(viewer::Feature::FrameHash))
        {
            features.set(viewer::Feature::FrameHash, false);
            std::printf("[fvm_viewer] MSAA: --frame-hash disabled (multisampled depth read)\n");
        }
        if (grantedSamples > 1 && features.is(viewer::Feature::Ssao))
        {
            features.set(viewer::Feature::Ssao, false);
            std::printf("[fvm_viewer] MSAA: SSAO disabled (multisampled depth resolve)\n");
        }
    }

    // Compile the shared shader programs now, while the window is starting
    // up, instead of on the first HUD click (~27 ms stall). Idempotent; if
    // the app was launched with a model the later Pipeline::initialize reuses
    // these programs.
    {
        std::string warmErr;
        if (!gpu::Pipeline::warmupShaders(g, &warmErr))
        {
            std::fprintf(stderr, "[fvm_viewer] shader warmup failed: %s\n",
                         warmErr.empty() ? "(no message)" : warmErr.c_str());
            pauseIfInteractive();
            return 5;
        }
    }

    return 0;
}

void viewer::ViewerApp::initializeHud()
{
    // --- ImGui: Win32 backend hooked into the OSG-created window -------------
    if (osgViewer::GraphicsWindowWin32* win32 =
            dynamic_cast<osgViewer::GraphicsWindowWin32*>(gc.get()))
    {
        hwnd = win32->getHWND();
    }
    // --offscreen has no visible window and no input pump: skip the HUD
    // entirely (its Win32 backend also expects the window proc chain).
    if (hwnd && !offscreen)
    {
        const std::string fontPath = exeDir + "/fonts/simsun.ttc";
        std::string hostError;
        if (!viewer::initImGuiHost(hwnd, fontPath, hudFontSize, &hostError))
        {
            std::fprintf(stderr, "[fvm_viewer] ImGui init failed: %s\n", hostError.c_str());
        }
        else
        {
            hudReady = true;
            std::printf("[fvm_viewer] ImGui HUD ready (font: %s)\n",
                        viewer::fontLoaded() ? "SimSun" : "default");
        }
    }
    else
    {
        std::printf("[fvm_viewer] not a Win32 window; HUD disabled\n");
    }
}

int viewer::ViewerApp::initializePipeline()
{
    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_LESS);

    // Backface culling is safe when the converter unified triangle winding
    // against the shading normals AND the scene has no mirrored instances
    // (a negative scale flips the screen-space winding of the shared
    // geometry, which one per-scene GL cull mode cannot express).
    // --no-backface always wins, for A/B benchmarking.
    // Lazy model-linked objects: with no model at startup they stay null and
    // the Files panel drives the first loadModel(), which builds everything.
    if (model.instanceCount() > 0)
        updateCullState(model);

    // Sustained active-set cost cap (instance-equivalent units). Derived from
    // the measured GPU draw time: grows while the frame has headroom, shrinks
    // when the draw leaves the target-fps deadzone. 0 = recompute on the next
    // frame (model reload).
    // Shared by CLI startup and the deferred HUD model load; previously the
    // same six lines existed twice and the second copy forgot a setter.

    if (model.instanceCount() > 0 && !createModelObjects(&errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pipeline init failed: %s\n",
                     errorText.empty() ? "(no message)" : errorText.c_str());
        pauseIfInteractive();
        return 5;
    }
    applyVramBudget(g);

    // One config snapshot reconfigures every module. No per-frame setters and
    // no duplicated setup at the model-load site below.
    featureConnections.push_back(bus.configChanged.connect(
        [this](const viewer::FeatureConfig& cfg) { applyFeatureConfig(cfg); }));
    featureConnections.push_back(bus.gpuSample.connect(
        [&](const viewer::GpuSampleEvent& e) { budgetController.onGpuSample(e); }));
    featureConnections.push_back(bus.cameraJump.connect(
        [&]() { budgetController.onCameraJump(); }));
    bus.configChanged.emit(features);

    // Pick target is model-independent (an FBO), so it is created up front
    // even for an empty start.
    if (!pickTarget.initialize(g, width, height, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pick target failed: %s\n", errorText.c_str());
        pauseIfInteractive();
        return 6;
    }

    return 0;
}

void viewer::ViewerApp::frameCameraAndState()
{
    center = {
        (model.header().min[0] + model.header().max[0]) * 0.5f,
        (model.header().min[1] + model.header().max[1]) * 0.5f,
        (model.header().min[2] + model.header().max[2]) * 0.5f
    };
    // Mutable: an empty start has radius 0, and loadModel() (HUD click)
    // refocuses the camera and recomputes these so the far plane covers the
    // newly loaded model. Keeping them const left far=100 and culled it away
    // (visible=0 after a click, while a command-line load showed everything).
    radius = 0.5f * std::sqrt(
        (model.header().max[0] - model.header().min[0]) * (model.header().max[0] - model.header().min[0]) +
        (model.header().max[1] - model.header().min[1]) * (model.header().max[1] - model.header().min[1]) +
        (model.header().max[2] - model.header().min[2]) * (model.header().max[2] - model.header().min[2]));

    camera.focus = center;
    camera.pivot = center;
    camera.pitch = orbitPitch;
    // Box-fit the model AABB (viewer::fitViewDistance in viewer_math.cpp);
    // an empty start parks the camera at 10 until loadModel() refocuses on
    // the chosen model.
    {
        const float fit = viewer::fitViewDistance(model.header().min,
                                                  model.header().max,
                                                  static_cast<float>(width),
                                                  static_cast<float>(height), 0.9f, orbitPitch);
        camera.distance = fit > 0.0f
            ? std::max(fit * orbitDistanceScale, 1.0f)
            : 10.0f;
    }
    minDistance = std::max(radius * 0.01f, 0.001f);
    // Bounds-center refocus target: F snaps the orbit pivot back to the
    // loaded model's center at the default framing distance (pan can carry
    // the camera far away, and loadModel() keeps these in sync on reload).
    modelCenter = center;
    modelDefaultDistance = camera.distance;
    // Multi-select (roadmap P1): one uint per instance, uploaded on change.
    // selectedId remains "last picked" for the property panel/HUD; the mask
    // is the multi-selection truth used for the tint and isolate mode.
    // Ctrl held when the current press started: click toggles membership
    // instead of replacing the set (captured at PUSH because the release
    // event may arrive with different modifiers).
    // Button held when the drag started (OSG button mask). MMB drag pans,
    // everything else orbits. A LEFT press sets the orbit centre at the
    // pressed point; only a completed click (press+release within 3 px)
    // commits the selection highlight, so drags never touch it.
    // Instance encoded+1 under the press point (0 = miss). Committed as the
    // selection on RELEASE only when the gesture was a click.
    // Shift+LMB drag rectangle selection (CPU projected AABB centers).
    // Non-zero when a headless gate (--validate / --pick-test) fails, so
    // scripts and CI can trust the exit status instead of scraping text.

    // Cached for the Statistics panel. Mutable because the modelLoaded slot
    // recomputes it after a HUD reload (a const copy used to go stale).
    modelStats = computeModelStats(model);

    // All adaptive-budget state now lives in BudgetController; the frame loop
    // only feeds it GPU samples and reads the budget back. Interaction timing
    // stays here because it belongs to input, not to the controller.
    // Alternating-frame counter for the Hi-Z frame-budget slicing below.


    // UI-facing events: producers (pick, HUD reload, conversion poll) emit
    // and slots wired further down react. Single-threaded by design; the
    // whole viewer loop runs on the main thread.

    // Selection commit shared by the interactive click and the headless
    // pick test. additive=false replaces the whole set (Navisworks "select");
    // additive=true (Ctrl held at press time) toggles one instance. The mask
    // uploads immediately - once per click, never per frame.




    // Pixel pick: resolve a screen pixel to an instance and a world point,
    // and re-seat the orbit pivot there (the camera view does not change).
    // commitSelection=false is used by the press half of a gesture: the
    // pivot must move at press time so a drag revolves around the pressed
    // point, but the selection highlight is only committed for a real click
    // (press+release without movement). Returns false on a miss, leaving the
    // pivot untouched.

    osgViewer::GraphicsWindow* window =
        dynamic_cast<osgViewer::GraphicsWindow*>(gc.get());
    events = window ? window->getEventQueue() : nullptr;


    // --- Model reload / conversion (HUD file list) ---------------------------
    refreshFileLists();


    // Reload the pipeline against a different file. Everything that holds a
    // model reference is rebuilt in dependency order.


    // HUD draw-data vertex count of the last built ImGui frame (0 = no
    // visible windows); printed by the 1 Hz summary for diagnosis.
    // Hoisted out of the frame loop so the validation pass can replay the
    // last camera setup.
    eyePos = center;
    // Scratch buffer for the per-frame tile-visibility poll: the scheduler
    // copies the data, so one buffer serves every frame.
    // Scratch buffer for the IO-pending hint (cost model: instance chunks
    // not resident). Filled only in cost-weighted mode.

    // Number of completed profiled frames (one endFrame() per iteration).

}

void viewer::ViewerApp::connectAndProfile()
{
    // Slot wiring lives in ViewerApp::connectSlots() (called below); the
    // Connection handles are kept in _slotConnections for the whole
    // program duration, since an earlier scope exit would RAII-disconnect
    // the slots while the frame loop still needs them.
    // HUD clicks must not rebuild the GPU pipeline inline: doing GL work in
    // the middle of ImGui's frame construction stalls the window (the old
    // "select an FVM and it freezes" bug). Instead the click only publishes
    // a path; the frame loop consumes it at a safe point below, before any
    // drawing, so the load never interleaves with ImGui/OSG state.
    // The request slot is drained at the top of the frame, so testing
    // loadRequestPath.empty() in the HUD (drawn later that same frame) always
    // saw an empty string and the "loading" hint never appeared. Keep a
    // separate latch that is set when the request is queued and cleared only
    // after loadModel has finished, so the user gets visible feedback.

    // All signal subscriptions (modelLoaded/conversionFinished/
    // instancePicked/selectionChanged/visibility/load-requested) live in
    // ViewerApp::connectSlots(); connections are kept in _slotConnections.
    connectSlots();

    if (!profileLogPath.empty())
        fvm::profile::enableFrameLog(true);

    // --switch-to test hook: after the delay, queue the model through the
    // exact same path the HUD Selectable click uses (requestModelLoad), so a
    // headless run validates click-to-load timing without GUI input.
}

int viewer::ViewerApp::initialize()
{
    locateAssetsAndDirs();
    if (const int rc = loadStartupModel()) return rc;
    if (const int rc = createWindowAndGlContext()) return rc;
    if (const int rc = checkMultisampleAndWarmShaders()) return rc;
    initializeHud();
    if (const int rc = initializePipeline()) return rc;
    frameCameraAndState();
    connectAndProfile();
    return 0;
}

void viewer::ViewerApp::run()
{
    using viewer::halton;
    constexpr int kInteractiveMs = 300;
    const auto benchStart = std::chrono::high_resolution_clock::now();
    // Scripted camera motion (--motion-test): deterministic phases so the
    // scheduling log can be compared across runs. Timings, in seconds from
    // the first frame: settle 0-2, orbit 2-6 (180 deg), idle 6-8, pitch 8-10,
    // idle 10-12, zoom 12-16, backfill 16+.
    double motionStart = -1.0;
    double motionT = 0.0;
    const char* motionPhase = "static";
    float motionBaseYaw = 0.0f, motionBasePitch = 0.0f, motionBaseDist = 1.0f;
    bool motionTeleported = false;
    // Teleport detection publishes to the bus; the budget controller owns
    // the burst window and its ramp-down.
    float jumpPrevEye[3] = {0, 0, 0};
    bool jumpPrevValid = false;
    std::vector<uint8_t> tileMask;
    std::vector<uint8_t> tileIoPending;
    bool switchTriggered = false;
    // --cap-rotate-test probe state: longest run of frames where an on-screen
    // tile was blocked by the sustained cap while nothing was evicted.
    int capStuckFrames = 0;
    int capStuckMax = 0;
    // Frame time of the previous iteration, used by the WASD free-fly step.
    float moveDt = 1.0f / 60.0f;
    if (capRotateTest) features.set(viewer::Feature::Telemetry, true);
    // CLI node selection must exist before the loop for scheduling A/B.
    applyPendingSelection();
    const auto loopStart = std::chrono::high_resolution_clock::now();

    while (!done)
    {
        fvm::profile::beginFrame();
        if (!switchTriggered && !switchToPath.empty() && switchAfterSec >= 0.0)
        {
            const double elapsed = std::chrono::duration<double>(
                std::chrono::high_resolution_clock::now() - loopStart).count();
            if (elapsed >= switchAfterSec)
            {
                switchTriggered = true;
                std::printf("[switch-to] t=%.2fs queueing %s (infinite budget for load)\n",
                            elapsed, switchToPath.c_str());
                modelLoadRequested.emit(switchToPath);
            }
        }
        const auto frameStart = std::chrono::high_resolution_clock::now();
        {
            FVM_SCOPED_TIMER("events");
            processEvents();
        }
        gc->makeCurrent();

        // Consume any model load requested by the HUD at a safe point: GL
        // context is current, but no ImGui drawing has started yet, so the
        // pipeline rebuild cannot corrupt ImGui/OSG render state.
        // Deferred model load. The HUD click only queues a path; the actual
        // GL work runs here at a safe point. We spend ONE frame with the
        // "loading" hint visible before touching the pipeline: that frame's
        // HUD draws the hint, then the next frame does the synchronous upload
        // with the hint still on screen. Without this split the hint and the
        // stall land in the same frame and the user sees only a freeze.
        {
            std::string requested;
            {
                std::lock_guard<std::mutex> lock(loadRequestMutex);
                requested = loadRequestPath;
            }
            if (!requested.empty())
            {
                if (!loadArmed)
                    loadArmed = true;        // frame 1: hint drawn, no GL work
                else
                {
                    takeLoadRequest();       // frame 2: drain and load
                    loadModel(requested);
                    clearLoadLatchNextFrame = true;
                }
            }
            else if (clearLoadLatchNextFrame)
            {
                loadInProgress.store(false);
                clearLoadLatchNextFrame = false;
            }
        }

        if (features.is(viewer::Feature::Telemetry))
        {
            const double nowS = std::chrono::duration<double>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            // Start the timeline only once the model is loaded: the load
            // re-frames the camera, so capturing the base before that would
            // make the script depend on when the load happened.
            if (motionStart < 0.0)
            {
                if (!pipeline || model.instanceCount() == 0)
                {
                    motionPhase = "loading";
                    motionT = 0.0;
                }
                else
                {
                    motionStart = nowS;
                    motionBaseYaw = camera.yaw;
                    motionBasePitch = camera.pitch;
                    motionBaseDist = camera.distance;
                    std::printf("[motion] base yaw=%.6f pitch=%.6f dist=%.4f focus=(%.3f, %.3f, %.3f)\n",
                                camera.yaw, camera.pitch, camera.distance,
                                camera.focus.x, camera.focus.y, camera.focus.z);
                }
            }
            motionT = nowS - motionStart;
            bool moving = false;
            if (motionT >= 2.0 && motionT < 6.0)
            {
                camera.yaw = motionBaseYaw +
                             3.14159265f * static_cast<float>((motionT - 2.0) / 4.0);
                motionPhase = "orbit";
                moving = true;
            }
            else if (motionT >= 6.0 && motionT < 8.0)
            {
                // Snap to the exact phase-end values. Interpolating up to the
                // last frame that happened to fall inside a phase leaves a
                // frame-rate dependent residue, which made two runs of the
                // same script end at different cameras - and any A/B
                // comparison between them meaningless.
                camera.yaw = motionBaseYaw + 3.14159265f;
                camera.pitch = motionBasePitch;
                camera.distance = motionBaseDist;
                motionPhase = "idle1";
            }
            else if (motionT >= 8.0 && motionT < 10.0)
            {
                camera.pitch = motionBasePitch -
                               0.7f * static_cast<float>((motionT - 8.0) / 2.0);
                motionPhase = "pitch";
                moving = true;
            }
            else if (motionT >= 10.0 && motionT < 12.0)
            {
                camera.yaw = motionBaseYaw + 3.14159265f;
                camera.pitch = motionBasePitch - 0.7f;
                camera.distance = motionBaseDist;
                motionPhase = "idle2";
            }
            else if (motionT >= 12.0 && motionT < 16.0)
            {
                camera.distance = motionBaseDist *
                                  (1.0f - 0.65f * static_cast<float>((motionT - 12.0) / 4.0));
                motionPhase = "zoom";
                moving = true;
            }
            else if (motionT >= 16.0)
            {
                if (!motionTeleported)
                {
                    // Instant 180-degree jump: exercises the re-sort path
                    // without the gradual orbit continuously re-prioritising.
                    // Snapped to exact values so the final camera does not
                    // depend on which frame landed in which phase.
                    camera.yaw = motionBaseYaw + 2.0f * 3.14159265f;
                    camera.pitch = motionBasePitch - 0.7f;
                    camera.distance = motionBaseDist;
                    motionTeleported = true;
                    lastInputTime = std::chrono::steady_clock::now();
                }
                motionPhase = (motionT < 16.3) ? "teleport" : "backfill";
            }
            else
                motionPhase = (motionT < 2.0) ? "settle" : "idle";
            // Scripted motion must count as user input, otherwise the
            // interaction budget clamp and the idle-backfill switch would
            // never be exercised.
            if (moving)
                lastInputTime = std::chrono::steady_clock::now();
        }

        {
            FVM_SCOPED_TIMER("camera");
            // WASD/E/C free-fly: move along the current camera basis (E/C on
            // world up) at a scene-relative speed; focus and pivot travel
            // together so the orbit centre stays glued to the scene.
            if (keyForward || keyBack || keyLeft || keyRight || keyUp || keyDown)
            {
                const float step = moveSpeed * std::max(radius, 1.0f) * 0.6f * moveDt;
                viewer::vec3 d(0.0f);
                const viewer::vec3 fwd = camera.forward();
                const viewer::vec3 right = camera.right();
                if (keyForward) d += fwd * step;
                if (keyBack) d -= fwd * step;
                if (keyRight) d += right * step;
                if (keyLeft) d -= right * step;
                if (keyUp) d.z += step;
                if (keyDown) d.z -= step;
                camera.focus += d;
                camera.pivot += d;
                lastInputTime = std::chrono::steady_clock::now();
            }
            eyePos = camera.eye();
            const viewer::mat4 viewM = viewer::lookAtRH(eyePos, camera.focus, viewer::vec3(0, 0, 1));
            // Adaptive near plane. A fixed 0.1 against a far plane of
            // radius*20 collapses the whole scene into the last 0.02% of the
            // depth range (measured: [0.9998, 1.0] on a 450-unit scene),
            // which destroys depth precision and makes Hi-Z occlusion
            // impossible. 1% of the orbit distance keeps ~5-6 significant
            // digits at the model while staying outside anything the user
            // can orbit into (the pivot sits on the model surface).
            const float nearPlane = std::max(0.05f, camera.distance * 0.01f);
            const viewer::mat4 projM = viewer::perspectiveZO(0.9f, static_cast<float>(width) / height, nearPlane,
                                       std::max(radius * 20.0f, 100.0f));
            viewer::flatten(viewM, view);
            viewer::flatten(projM, proj);
            // Scheduler matrix: un-jittered. TAA's subpixel jitter changes
            // viewProj every frame, which would invalidate the tile priority
            // order and force a re-sort every _resortMinFrames frames for a
            // priority change far below one pixel. Streaming priority only
            // needs the stable matrix; the draw below still uses the jittered
            // one.
            auto buildViewProj = [&](const float* projIn, float* out) {
                for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r)
                    out[c*4+r] = projIn[0*4+r]*view[c*4+0] + projIn[1*4+r]*view[c*4+1] + projIn[2*4+r]*view[c*4+2] + projIn[3*4+r]*view[c*4+3];
            };
            buildViewProj(proj, schedulerViewProj);
            // TAA Halton jitter (default off): jitter projection, un-jitter in TAA resolve.
            float taaJitterUv[2] = {0.0f, 0.0f};
            if (taaEnabled && width > 0 && height > 0) {
                // Advance the jitter sequence only while the view changes.
                // A static camera otherwise re-samples a different subpixel
                // offset every frame and the 90%-history blend never
                // converges - the model shimmers/flickers on edges forever.
                static viewer::vec3 lastTaaEye;
                static viewer::vec3 lastTaaFocus;
                static float lastTaaDist = -1.0f;
                const viewer::vec3 eyeNow = camera.eye();
                const bool viewMoved = lastTaaDist < 0.0f ||
                    glm::length(eyeNow - lastTaaEye) > 1e-5f ||
                    glm::length(camera.focus - lastTaaFocus) > 1e-5f ||
                    std::fabs(camera.distance - lastTaaDist) > 1e-5f;
                lastTaaEye = eyeNow;
                lastTaaFocus = camera.focus;
                lastTaaDist = camera.distance;
                if (viewMoved) ++taaFrameIndex;
                const int ji = (taaFrameIndex % 8) + 1;
                const float jx = halton(ji, 2) - 0.5f;
                const float jy = halton(ji, 3) - 0.5f;
                taaJitterUv[0] = jx / (float)width;
                taaJitterUv[1] = jy / (float)height;
                proj[8] += 2.0f * taaJitterUv[0];   // NDC x offset
                proj[9] += 2.0f * taaJitterUv[1];   // NDC y offset
            }
            // vp = proj * view (column-major)
            buildViewProj(proj, viewProj);
            glm::mat4 vpMat(1.0f);
            std::memcpy(&vpMat[0][0], viewProj, sizeof(float) * 16);
            viewer::buildFrustum(vpMat, frustum);
            if (pipeline) pipeline->setTaaJitter(taaJitterUv[0], taaJitterUv[1], taaPrevJitterUv[0], taaPrevJitterUv[1]);
            // The frame index advanced above only when the view moved.
            taaPrevJitterUv[0] = taaJitterUv[0]; taaPrevJitterUv[1] = taaJitterUv[1];
        }
        const float eyeArr[3] = {eyePos.x, eyePos.y, eyePos.z};
        if (pipeline && scheduler && radius > 0.0f)
        {
            const float dx = eyePos.x - jumpPrevEye[0];
            const float dy = eyePos.y - jumpPrevEye[1];
            const float dz = eyePos.z - jumpPrevEye[2];
            if (jumpPrevValid &&
                dx * dx + dy * dy + dz * dz > radius * radius * 0.25f)
                bus.cameraJump.emit();
            jumpPrevEye[0] = eyePos.x;
            jumpPrevEye[1] = eyePos.y;
            jumpPrevEye[2] = eyePos.z;
            jumpPrevValid = true;
        }
        // Streaming priority is the tile's projected area in pixels, so the
        // scheduler needs the exact matrix and viewport used for the draw.
        // While the user navigates only on-screen tiles may consume budget;
        // once idle the walk continues and backfills the rest
        // (NAVISWORKS_PIPELINE 4.1 / section 3).
        if (scheduler)
        {
            scheduler->setViewProjection(schedulerViewProj, width, height);
            const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - lastInputTime).count();
            scheduler->setBackfill(idleMs >= kInteractiveMs);
            // Interaction-only LOD proxy degrade (PARITY_ROADMAP 8.2 P0):
            // while the user navigates, instances below lodProxyPx projected
            // pixels draw as 12-triangle AABB boxes through the proxy pass;
            // idle frames arm 0 and draw full geometry, so the image at rest
            // is bit-identical to the pre-feature path (Gate: --frame-hash
            // A/B). Picking never degrades (renderPick ignores this).
            if (pipeline)
            {
                const bool interactingNow = idleMs < kInteractiveMs;
                pipeline->setLodProxy(
                    features.is(viewer::Feature::LodProxyDegrade) && interactingNow
                        ? features.lodProxyPx
                        : 0.0f);
                // SSAO is a subtle effect on a moving image: skip it while the
                // camera is interacting (the policy allows degrading during
                // motion) and restore it as soon as the motion stops.
                pipeline->setSsaoEnabled(features.is(viewer::Feature::Ssao) &&
                                          !interactingNow);
            }
            // Hi-Z tile-visibility readback (PARITY_ROADMAP 8.2 P0, round
            // 26): feed the freshest completed GPU mask to the scheduler as
            // an ORDERING hint - visible tiles consume the budget first,
            // masked-out tiles stream in the second pass and backfill still
            // completes the model. The poll is fence-gated and never
            // blocks; the data is a few frames stale by design.
            if (pipeline && features.is(viewer::Feature::HizOcclusion) &&
                model.tileCount() > 0)
            {
                while (pipeline->pollTileVisibleMask(g, &tileMask))
                {
                    scheduler->setTileOcclusionMask(&tileMask);
                    // Coverage/drawn counts describe the same snapshot as the
                    // mask, so they only change when a new mask arrives. A
                    // static viewpoint now reuses the cached mask (no new
                    // snapshot), which keeps this O(T) copy off the frame path.
                    // The pipeline-owned vectors are passed straight through;
                    // the scheduler copies internally.
                    scheduler->setTileCoverage(&pipeline->lastTileCoverage());
                    scheduler->setTileDrawn(&pipeline->lastTileDrawn());
                }
            }
        }

        ::glViewport(0, 0, width, height);
        ::glClearColor(backgroundColor.x, backgroundColor.y, backgroundColor.z, 1.0f);
        // The offscreen path clears the scene FBO itself and blits the full
        // window, so clearing the default framebuffer here is redundant. The
        // clear color still has to be set: render()'s scene clear uses it.
        // Direct-to-default rendering (or a failed target allocation) keeps
        // the clear.
        if (!pipeline || !pipeline->offscreenTargets() || !pipeline->renderTargetsValid())
            ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        if (pipeline && scheduler)
        {
            // Scope the timer to update() only: the surrounding block also
            // renders and updates Hi-Z, which must not be attributed to the
            // scheduler.
            const std::vector<uint8_t>* activationPtr = nullptr;
            {
                FVM_SCOPED_TIMER("sched");
                activationPtr = &scheduler->update(eyeArr);
            }
            const std::vector<uint8_t>& activation = *activationPtr;

            const auto idleMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - lastInputTime).count();

            // Scheduling telemetry for --motion-test: 4 Hz snapshots so the
            // log shows how active/visible evolve during motion and after it.
            if (features.is(viewer::Feature::Telemetry) && (frameIndex % 15) == 0)
            {
                viewer::FrameEvent frame;
                frame.motionT = motionT;
                frame.phase = motionPhase;
                frame.interacting = idleMs < kInteractiveMs;
                static uint64_t lastVisibleTelemetry = 0;
                uint64_t visibleNow = 0;
                if (pipeline->pollVisibleCount(g, &visibleNow))
                    lastVisibleTelemetry = visibleNow;
                viewer::ScheduleSnapshot snapshot;
                snapshot.active = scheduler->activeInstanceCount();
                snapshot.visible = lastVisibleTelemetry;
                snapshot.total = model.instanceCount();
                snapshot.evictedLast = scheduler->evictedTilesLastUpdate();
                snapshot.evictedTotal = scheduler->evictedTilesTotal();
                snapshot.activeTiles = scheduler->activeTileCount();
                snapshot.avgGpuDrawMs = pipeline->stats().avgGpuDrawMs();
                snapshot.resortMinFrames = scheduler->resortMinFrames();
                snapshot.costCap = scheduler->activeCostCap();
                snapshot.centerCoverage = scheduler->centerCoverage();
                snapshot.coverageActive = scheduler->coverageActive();
                snapshot.selectedActive = scheduler->selectedTilesActive();
                snapshot.selectedTotal = scheduler->selectedTilesCount();
                snapshot.movingCulled = scheduler->movingCulledTiles();
                snapshot.prefetchHits = scheduler->prefetchHits();
                snapshot.activeCost = scheduler->activeCost();
                schedTelemetry.log(frame, budgetController, snapshot);
            }

            {
                FVM_SCOPED_TIMER("render");
                const gpu::Pipeline::PbrStyle pbr{pbrRoughness, pbrMetalness};
                pipeline->setLighting(lightDirection, lightIntensity);
                pipeline->setFog(fogEnabled, fogStart, fogEnd, fogColor);
                pipeline->setClipPlane(clipEnabled, clipAxis, clipValue, clipInvert);
                // Cross-module residency priority: instance chunk loading
                // follows the scheduler's tile order (screen priority).
                pipeline->setTileLoadPriority(&scheduler->tilePriorities(), scheduler->orderVersion());
                pipeline->setTileLoadOrder(&scheduler->tileOrder(), scheduler->orderVersion());
                pipeline->render(g, viewProj, frustum, &eyePos.x, activation,
                                 width, height, pbr);
            }
            if (features.is(viewer::Feature::HizOcclusion))
            {
                // Capture the just-drawn depth and rebuild the max pyramid;
                // the next frame's phase 1.5 tile test consumes it. Must run
                // before the buffer swap, after every scene draw.
                FVM_SCOPED_TIMER("hiz");
                // Frame-budget slicing: when the measured GPU cost is above
                // the target deadzone, rebuild on alternate frames only. The
                // pyramid feeds the conservative tile test and the scheduler's
                // ordering hint, so one extra frame of staleness is safe
                // (camera motion already skips the test entirely).
                const bool hizOverBudget =
                    budgetController.controllerMs() > budgetController.shrinkAboveMs();
                if (!hizOverBudget || (hizSliceCounter++ & 1) == 0)
                    pipeline->updateHiZ(g, pipeline->scaledWidth(width),
                                        pipeline->scaledHeight(height), eyeArr);
            }
            {
                FVM_SCOPED_TIMER("cull_poll");
                pipeline->pollGpuCullMs(g);
                pipeline->pollInstanceCullMs(g);
                pipeline->pollGpuDrawMs(g);
                viewer::GpuSampleEvent sample;
                sample.gpuMs = pipeline->stats().lastGpuDrawMs +
                               pipeline->stats().lastGpuCullMs;
                sample.sampleCount = pipeline->stats().gpuDrawSamples;
                bus.gpuSample.emit(sample);
            }
        }

        drawHud();

        {
            FVM_SCOPED_TIMER("swap");
            if (features.is(viewer::Feature::Present)) gc->swapBuffers();
        }

        const double frameMs = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - frameStart).count();
        // Instance-unit working-set controller (--instance-cap-auto, default):
        // the cost cap's static model settles far below the real 60 fps
        // ceiling, so this controller drives the scheduler's hard instance cap
        // instead. Fixed 2 s frame-time window (a frame-count window changes
        // meaning with fps), one deterministic step per 500 ms. State lives in
        // ViewerApp members and is reset on model load.
        //   -15% when the window's p90 frame time exceeds 1.10x the target
        //   +3%  when the window's p75 is below 1.02x the target
        // Growth uses p75 rather than p90: isolated tail spikes (present/OS
        // stalls) pushed the p90 above the grow threshold on every window and
        // stalled the working set far below the real ceiling (310k on MX550
        // sat at 28% content / 115 fps). The shrink guard still uses p90, and
        // a shrink clears the window so the next decision reads frames from
        // the new (smaller) working set rather than the old slow ones.
        // --all-tiles is the full-activation reference: never override it.
        if (instanceCapAuto && scheduler && !allTiles)
        {
            const double nowMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            instCapSamples.push_back(frameMs);
            instCapStamps.push_back(nowMs);
            while (!instCapStamps.empty() && nowMs - instCapStamps.front() > 2000.0)
            {
                instCapStamps.erase(instCapStamps.begin());
                instCapSamples.erase(instCapSamples.begin());
            }
            if (instCapValue == 0)
                instCapValue = std::max<size_t>(1, std::min<size_t>(
                    model.instanceCount(), std::max<size_t>(features.maxActive, 4096)));
            const double targetMs = budgetController.targetFpsEnabled()
                ? 1000.0 / budgetController.targetFps() : (1000.0 / 60.0);
            // Fast guard: when the last ~12 frames alone are badly over
            // target (p90 > 1.5x), the 2 s window is still dominated by the
            // pre-ramp fast frames. Shrink now instead of waiting for the
            // window to catch up - a 1M model on MX550 ramped to 300k+ active
            // and dipped to ~37 fps for seconds before the first decision.
            if (instCapSamples.size() >= 20 && nowMs - instCapLastDecisionMs >= 200.0)
            {
                const size_t m = std::min<size_t>(12, instCapSamples.size());
                std::vector<double> recent(instCapSamples.end() - m, instCapSamples.end());
                std::sort(recent.begin(), recent.end());
                const double recentP90 = recent[(m * 9) / 10];
                if (recentP90 > targetMs * 1.5)
                {
                    instCapValue = std::max<size_t>(4096, instCapValue * 85 / 100);
                    instCapSamples.clear();
                    instCapStamps.clear();
                    instCapLastDecisionMs = nowMs;
                }
            }
            if (nowMs - instCapLastDecisionMs >= 500.0 && instCapSamples.size() >= 20)
            {
                std::vector<double> sorted(instCapSamples);
                std::sort(sorted.begin(), sorted.end());
                const double p90 = sorted[(sorted.size() * 9) / 10];
                const double p75 = sorted[(sorted.size() * 3) / 4];
                if (p90 > targetMs * 1.10)
                {
                    instCapValue = std::max<size_t>(4096, instCapValue * 85 / 100);
                    // Drop the pre-shrink frame samples: they measured a
                    // working set that no longer exists (eviction follows the
                    // new cap within ~30 frames), and carrying them into the
                    // next decision made the controller read the old slow
                    // frames and shrink again - a cascade that overshot the
                    // equilibrium by several 15% steps.
                    instCapSamples.clear();
                    instCapStamps.clear();
                }
                else if (p75 < targetMs * 1.02)
                    instCapValue = std::min<size_t>(model.instanceCount(), instCapValue * 103 / 100);
                instCapLastDecisionMs = nowMs;
            }
            scheduler->setMaxActive(instCapValue);
            scheduler->setHardMaxActive(true);
            scheduler->setActiveCostCap(0);
            if ((frameIndex % 120) == 0)
                std::fprintf(stderr, "[inst-cap] cap=%zu active=%llu samples=%zu\n",
                             instCapValue,
                             static_cast<unsigned long long>(scheduler->activeInstanceCount()),
                             instCapSamples.size());
        }
        // Adaptive render scale (--render-scale auto): driven by the ACTUAL
        // frame time (mean of the last 8 frames), not the GPU draw estimate -
        // under vsync the frame is 16.7 ms at 60 fps even when the draw
        // estimate says otherwise. Down steps are proportional to the
        // overshoot, up steps are a gentle 5% with a longer cooldown; each
        // change recreates the render targets and resets the TAA history, so
        // the cooldown is time based.
        if (renderScaleAuto && pipeline)
        {
            renderScaleHistory[renderScaleHistPos] = frameMs;
            renderScaleHistPos = (renderScaleHistPos + 1) % 16;
            renderScaleHistCount = std::min(renderScaleHistCount + 1, 16);
            // Worst frame of the window, not the mean or median: the frame
            // distribution is bimodal (a few very slow frames), so the mean
            // is dominated by spikes while the median ignores them. Scaling
            // down on the worst frame and back up only when even the worst
            // recent frame is fast keeps the decision stable.
            double sorted[16];
            for (int i = 0; i < renderScaleHistCount; ++i) sorted[i] = renderScaleHistory[i];
            std::sort(sorted, sorted + renderScaleHistCount);
            // p90 of the window: tolerates one outlier frame but reacts to a
            // systematic tail (the distribution is bimodal, so mean/median
            // both mislead - see BENCHMARK 115).
            const double meanMs = sorted[(renderScaleHistCount * 9) / 10];
            const double sinceMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - renderScaleLastChange).count();
            // Metric switch for the A/B: the frame time is vsync-clamped to
            // ~16.7 ms at 60 Hz, so under vsync the controller can only ever
            // scale DOWN (the up threshold is unreachable) - the observed
            // ratchet. FVM_SCALE_GPU=1 drives it from the GPU draw time
            // instead, which still shows headroom under vsync.
            static const bool scaleUseGpu = std::getenv("FVM_SCALE_GPU") != nullptr;
            const double metricMs = scaleUseGpu ? budgetController.controllerMs() : meanMs;
            if (renderScaleHistCount >= 4 && sinceMs > renderScaleCooldownMs && metricMs > 0.0)
            {
                const double targetMs = budgetController.targetFpsEnabled()
                    ? 1000.0 / budgetController.targetFps() : (1000.0 / 60.0);
                const float cur = pipeline->renderScale();
                float next = cur;
                // Two control laws, A/B-able: the threshold heuristic (default)
                // and a PID (Filament's dynamic-resolution controller style).
                // FVM_SCALE_PID=1 selects the PID.
                static const bool scalePid = std::getenv("FVM_SCALE_PID") != nullptr;
                if (scalePid)
                {
                    // Positive error = headroom (frame faster than target).
                    const double error = (targetMs - meanMs) / targetMs;
                    renderScalePidIntegral =
                        std::clamp(renderScalePidIntegral + error * 0.1, -2.0, 2.0);
                    const double derivative = error - renderScalePidPrevError;
                    renderScalePidPrevError = error;
                    const double kp = 0.10, ki = 0.010, kd = 0.050;
                    const double u = kp * error + ki * renderScalePidIntegral + kd * derivative;
                    // Asymmetric: react quickly downwards, creep upwards.
                    const double step = std::clamp(u, -0.5, 0.03);
                    next = std::clamp(static_cast<float>(cur * (1.0 + step)), 0.25f, 1.0f);
                }
                else if (metricMs > targetMs * 1.10)
                    next = std::max(0.25f, cur * static_cast<float>(
                        std::clamp(targetMs / metricMs, 0.5, 0.95)));
                else if (metricMs < targetMs * 0.80)
                    next = std::min(1.0f, cur * 1.05f);
                if (std::fabs(next - cur) > 0.02f)
                {
                    pipeline->setRenderScale(next);
                    renderScaleCooldownMs = (next < cur) ? 200.0 : 5000.0;
                    renderScaleLastChange = std::chrono::steady_clock::now();
                    std::fprintf(stderr,
                                 "[render-scale] %.2f -> %.2f (metric %.2f ms, target %.2f ms)\n",
                                 cur, next, metricMs, targetMs);
                }
            }
        }
        moveDt = std::clamp(static_cast<float>(frameMs) / 1000.0f, 0.001f, 0.1f);
        hudAccum += frameMs;
        frameTimes.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - benchStart).count());
        // Bound the history: the HUD Statistics panel copies + sorts the
        // whole vector every frame, so unbounded growth taxed every frame
        // of a long session more than the last. Percentiles then describe
        // the recent window (benchmarks are far below the cap).
        if (frameTimes.size() > 16384)
            frameTimes.erase(frameTimes.begin(), frameTimes.begin() + 8192);
        ++frameIndex;

        // The controller owns every optimization knob for streaming; this
        // loop only supplies interaction timing and applies the result.
        const auto sinceInputMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - lastInputTime).count();
        const bool interacting = sinceInputMs < kInteractiveMs && scheduler != nullptr;
        budgetController.update(interacting,
                                scheduler ? scheduler->complete() : true);
        if (scheduler)
        {
            // --all-tiles is the explicit full-activation reference: pin the
            // per-frame streaming budget so the AIMD cannot slow the ramp (the
            // sustained cost cap is already disabled for this mode).
            scheduler->setBudget(allTiles ? model.instanceCount() + 1
                                          : budgetController.budgetFor(interacting));
        }
        // Single controller output for IO as well: instance chunk uploads and
        // geometry slab loads share the same per-frame allowance, so uploads
        // cannot bypass the frame budget the scheduler is held to. The
        // allowance is unlimited (0) unless the GPU cost is above the target
        // deadzone, and an explicit --chunk-load-budget still wins.
        if (pipeline)
        {
            const uint32_t ioLoads = chunkLoadBudget > 0
                ? static_cast<uint32_t>(chunkLoadBudget)
                : budgetController.ioLoadBudgetFor(interacting);
            pipeline->setInstanceMaxLoadsPerFrame(ioLoads);
            if (geomSlabSlots > 0) pipeline->setGeometryMaxLoadsPerFrame(ioLoads);
            // Same controller output drives the re-sort cadence: over budget
            // the priority order is rebuilt every 4th update instead of 2nd.
            if (scheduler) scheduler->setResortMinFrames(ioLoads > 0 ? 4u : 2u);

            // IO term of the cost model: tell the scheduler which tiles will
            // need an instance-chunk upload before they can draw. Only
            // cost-weighted mode consumes it, and only a chunked pool can have
            // a pending upload; with an unchunked pool the mask would be
            // all-zero yet still switch on the scheduler's O(T) telemetry
            // loop, so skip the whole probe in that case.
            if (scheduler && features.is(viewer::Feature::CostBudget) &&
                pipeline->instanceResidency().chunkCount > 0)
            {
                const size_t tiles = model.tileCount();
                if (tileIoPending.size() != tiles) tileIoPending.assign(tiles, 0);
                for (size_t t = 0; t < tiles; ++t)
                    tileIoPending[t] =
                        pipeline->tileInstanceChunksResident((uint32_t)t) ? 0 : 1;
                scheduler->setTileIoPending(&tileIoPending);
            }
        }

        // Sustained active-set cost cap: the streaming budget above limits
        // how many NEW instances may join per frame; this cap limits how much
        // geometry may stay active at once. It grows while the measured GPU
        // draw time is inside the target-fps deadzone and shrinks when the
        // draw leaves it, so an over-budget scene (1M pipes) stays progressive
        // at 60fps instead of activating everything and dropping to ~54fps.
        // --all-tiles is the explicit "activate everything" reference and
        // disables the cap; --no-cost-cap restores the old behaviour.
        if (scheduler && !instanceCapAuto)
        {
            if (capRotateTest)
            {
                // Automated deadlock probe: pin the cap at a quarter of the
                // model cost and disable growth. Rotating then brings new
                // tiles on screen that cannot activate unless the reclaim
                // pass evicts stale off-screen ones.
                const size_t pinned = std::max<size_t>(1024, scheduler->totalCost() / 4);
                scheduler->setActiveCostCap(pinned);
                activeCostCap = static_cast<double>(pinned);
            }
            else if (!costCap || allTiles)
            {
                scheduler->setActiveCostCap(0);
                activeCostCap = 0.0;
            }
            else
            {
                const size_t totalCost = scheduler->totalCost();
                if (totalCost > 0)
                {
                    if (activeCostCap <= 0.0)
                        activeCostCap = std::max(1024.0, static_cast<double>(totalCost) * 0.25);
                    const double controllerMs = budgetController.controllerMs();
                    if (controllerMs > 0.0)
                    {
                        // The cap targets the whole frame, not the streaming
                        // controller's conservative draw-only deadzone: at
                        // 60fps a 15.4ms GPU draw still leaves room for the
                        // present. Grow while the draw is comfortably under the
                        // frame target, freeze only when it approaches the
                        // target, so a scene that fits at 60fps (the gathered
                        // 1M case) can reach full activation.
                        const double targetMs = budgetController.targetFpsEnabled()
                            ? 1000.0 / budgetController.targetFps()
                            : (1000.0 / 60.0);
                        const double capShrinkMs = targetMs * 0.98;
                        const double capGrowMs = targetMs * 0.90;
                        const size_t activeCost = scheduler->activeCost();
                        // Debounce the shrink: the cap feeds back into the
                        // measured draw time with a lag, and reacting to one
                        // sample produced a 190k <-> 366k sawtooth (visible as
                        // active swinging 52k <-> 128k). Require three
                        // consecutive over-target samples.
                        costCapOverTargetSamples = (controllerMs > capShrinkMs)
                            ? costCapOverTargetSamples + 1 : 0;
                        if (costCapOverTargetSamples >= 3)
                        {
                            // Over the target: freeze the cap at the current
                            // working set. The active geometry cannot be
                            // unloaded without popping, so decaying the cap
                            // would only make the HUD lie; new tiles are
                            // blocked until eviction lowers the working set or
                            // the frame time recovers.
                            const double sustainable = activeCost > 0
                                ? static_cast<double>(activeCost) *
                                      (capShrinkMs / controllerMs)
                                : static_cast<double>(activeCostCap);
                            // Strategy B: let the cap fall below the active set
                            // so the scheduler can evict the lowest-priority
                            // on-screen tiles and recover the frame target
                            // (S1_Combined at full-model view is throughput
                            // bound with every tile visible). Step at most 6%
                            // per frame to avoid a single-frame mass pop; with
                            // --no-cap-evict-visible keep the old freeze (the
                            // cap never drops below the current working set).
                            const double floor = (capEvictVisible && activeCost > 0)
                                ? std::max(sustainable, static_cast<double>(activeCost) * 0.75)
                                : std::max(static_cast<double>(activeCost), sustainable);
                            activeCostCap = std::min(activeCostCap, floor);
                            // Hold the new cap for a while: the measured GPU
                            // time lags the activation by several frames, so
                            // immediate regrowth overshoots into a 52k<->128k
                            // oscillation.
                            costCapGrowLockFrame = frameIndex + 30;
                        }
                        else if (controllerMs < capGrowMs &&
                                 frameIndex > costCapGrowLockFrame)
                        {
                            // Calibrated growth: scale the working set by the
                            // measured headroom ratio instead of a fixed 3%
                            // per frame, clamped to [3%, 25%] so one
                            // optimistic sample cannot overshoot.
                            const double ratio = capGrowMs / std::max(controllerMs, 1e-3);
                            const double sustainable = activeCost > 0
                                ? static_cast<double>(activeCost) * ratio
                                : static_cast<double>(activeCostCap);
                            // Headroom-proportional growth: 2-5% per step near
                            // the target, 10-20% when far below it. A flat 2-5%
                            // took ~25 s to climb back from a shrink (the
                            // 20k-vs-77k equilibrium variance between runs).
                            const double growLo = (controllerMs < capGrowMs * 0.5) ? 1.10 : 1.02;
                            const double growHi = (controllerMs < capGrowMs * 0.5) ? 1.20 : 1.05;
                            activeCostCap = std::clamp(
                                sustainable,
                                static_cast<double>(activeCostCap) * growLo,
                                static_cast<double>(activeCostCap) * growHi);
                        }
                    }
                    activeCostCap = std::min(activeCostCap, static_cast<double>(totalCost));
                    // Floor: the cap must never ratchet the working set to
                    // nothing. If the measured time stays above the shrink
                    // threshold for reasons unrelated to active content
                    // (present wait), repeated proportional cuts would drain
                    // the scene to 0 (observed).
                    activeCostCap = std::max(activeCostCap,
                                             static_cast<double>(totalCost) * 0.40);
                    activeCostCap = std::max(activeCostCap, 1024.0);
                    scheduler->setActiveCostCap(static_cast<size_t>(activeCostCap));
                }
                else
                {
                    scheduler->setActiveCostCap(0);
                }
            }
        }

        if (capRotateTest && scheduler)
        {
            // Deadlock signature: an on-screen tile is cap-blocked while the
            // reclaim pass had nothing to evict - the visible region cannot
            // stream in. A healthy frame either evicts or is not blocked.
            if (scheduler->capBlockedOnScreen() && scheduler->evictedTilesLastUpdate() == 0 &&
                scheduler->offScreenActiveTiles() > 0)
                capStuckMax = std::max(capStuckMax, ++capStuckFrames);
            else
                capStuckFrames = 0;
        }

        // Close the per-frame profile snapshot now that every zone of this
        // iteration has been recorded.
        fvm::profile::endFrame();
        ++profileFrames;

        if (hudAccum > 1000.0)
        {
            // Non-blocking readback: the fence tells us which ring slot has
            // already finished on the GPU, so the HUD never stalls the loop.
            // With an empty scene there is no pipeline/scheduler yet - only
            // print the FPS line once a model has been loaded.
            uint64_t visible = 0;
            if (pipeline && scheduler)
            {
                if (pipeline->pollVisibleCount(g, &visible))
                    lastFrameVisible = static_cast<uint32_t>(visible);
                // hudReady/hudFeature make a disappearing HUD diagnosable from
                // the console: if they stay 1 while the overlay is gone, the
                // loop is still drawing it and the issue is elsewhere.
                std::printf("[hud] fps=%.1f cull=%.3fms draw=%.3fms active=%zu/%zu visible=%u selected=%s "
                            "hudReady=%d hudFeature=%d imguiVtx=%d\n",
                            1000.0 / (hudAccum / static_cast<double>(frameIndex)),
                            pipeline->stats().cullMs, pipeline->stats().drawMs,
                            scheduler->activeInstanceCount(), model.instanceCount(),
                            lastFrameVisible,
                            selectedId == 0xffffffffu ? "-" : std::to_string(selectedId).c_str(),
                            hudReady ? 1 : 0,
                            features.is(viewer::Feature::Hud) ? 1 : 0,
                            lastImGuiVtx);
                // Geometry slab residency: per-frame load/evict counters of the
                // most recent update (thrash shows up as loads ~ slots/frame).
                // Skipped entirely when the slab is not in use.
                const auto& gr = pipeline->geometryResidency();
                if (gr.chunkCount > 0)
                    std::printf("[geom-slab] loads/frame=%u evictions/frame=%u scan=%u residentChunks=%zu/%u slots=%u\n",
                                gr.loadsThisFrame, gr.evictionsThisFrame, gr.scanItemsThisFrame,
                                gr.residentChunkCount, gr.chunkCount, gr.slotCount);
            }
            hudAccum = 0.0;
            frameIndex = 0;
        }

        if (benchmarkFrames > 0 && static_cast<int>(frameTimes.size()) >= benchmarkFrames) break;
        if (benchmarkSeconds > 0.0 && frameTimes.back() >= benchmarkSeconds * 1000.0) break;
    }

    if (capRotateTest)
    {
        // The pinned cap must never leave the visible region stuck: more than
        // one second of frames blocked with zero evictions is a deadlock.
        // Calibrated 2026-12-12: 5 runs of the 77.5k-tile stress asset
        // (with and without visible eviction) all measured 0 stuck frames, so
        // the gate threshold is tight instead of the old uncalibrated 120.
        const bool ok = capStuckMax < 10;
        std::printf("[cap-rotate-test] stuckFramesMax=%d %s\n",
                    capStuckMax, ok ? "PASS" : "FAIL");
        if (!ok) exitCode = 1;
    }
    printFrameHashAndSummary();
    runHeadlessTests();

    if (hudReady)
    {
        viewer::shutdownImGuiHost();
    }
    pickTarget.destroy(g);
    if (pipeline) pipeline->release(g);   // null when no model was ever loaded
    if (convertJob.active)
    {
        TerminateProcess(convertJob.pi.hProcess, 1);
        CloseHandle(convertJob.pi.hProcess);
        CloseHandle(convertJob.pi.hThread);
    }

}

int main(int argc, char** argv)
{
    // Diagnostics are printed to stdout while the GUI runs; force unbuffered
    // so redirected logs (or a console) show events immediately instead of
    // being lost when the process is killed.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc == 2 && (std::strcmp(argv[1], "--help") == 0 || std::strcmp(argv[1], "-h") == 0))
    {
        printUsage();
        return 0;
    }

    viewer::ViewerApp app;
    viewer::parseCliOptions(argc, argv, app, app.features);

    const int initCode = app.initialize();
    if (initCode != 0) return initCode;

    app.run();
    return app.exitCode;
}
