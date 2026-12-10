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

#include <imgui.h>
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"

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

// forward declaration from backends/imgui_impl_win32.cpp
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Hybrid (Optimus/PowerXpress) laptops default to the integrated GPU for
// ordinary EXEs. These exported symbols are the documented way to ask the
// NVIDIA/AMD driver to prefer the discrete GPU (e.g. GeForce MX550) for this
// process. Print GL_RENDERER at startup so the choice is verifiable.
extern "C" {
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 0x00000001;
}

namespace {

WNDPROC g_prevWndProc = nullptr;

// ImGui gets every message first (so its input state stays current). When a
// HUD window owns the mouse/keyboard, the message must NOT also reach OSG:
// otherwise clicking a file entry in the picker also fires OSG's PUSH/RELEASE,
// and on RELEASE the scene pick runs a synchronous glReadPixels that freezes
// the window. Forward only input that ImGui did not consume.
LRESULT WINAPI viewerWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
    const ImGuiIO* io = ImGui::GetCurrentContext() ? &ImGui::GetIO() : nullptr;
    if (io)
    {
        switch (msg)
        {
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP:
        case WM_MBUTTONDOWN:
        case WM_MBUTTONUP:
        case WM_MOUSEMOVE:
        case WM_MOUSEWHEEL:
            if (io->WantCaptureMouse)
                return 0;
            break;
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_CHAR:
            if (io->WantCaptureKeyboard)
                return 0;
            break;
        default:
            break;
        }
    }
    return CallWindowProcW(g_prevWndProc, hWnd, msg, wParam, lParam);
}

// Navisworks-style box fit: the distance at which the model AABB fills the
// viewport. The old bounding-sphere heuristic (radius * 2.5) over-frames
// elongated buildings - the 298 m HITOS hall rendered as a 45-px sliver and
// a center-screen pick hit the background. Fitting each axis against its
// matching half-FOV keeps the model as large as the frustum allows.
// fitViewDistance / pick unprojection live in viewer_math.cpp (shared with
// fbx_direct); the camera state machine is OrbitCamera in viewer_common.h.

} // namespace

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

    const int width = 1280, height = 720;
    // All optimization switches come from one generated config; no module
    // reads argv, and the frame loop never sets another module's enabled flag.
    viewer::ViewerApp app;
    auto& features = app.features;
    auto& bus = app.bus;
    auto& budgetController = app.budgetController;
    auto& schedTelemetry = app.schedTelemetry;
    auto& featureConnections = app.featureConnections;
    // Command-line options live in CliOptions (cli_options.h); the aliases
    // below keep their historical local names for the rest of main().
    viewer::CliOptions& opt = app;
    viewer::parseCliOptions(argc, argv, opt, features);
    auto& modelPath = opt.modelPath;
    auto& benchmarkSeconds = opt.benchmarkSeconds;
    auto& benchmarkFrames = opt.benchmarkFrames;
    auto& allTiles = opt.allTiles;
    auto& pickTest = opt.pickTest;
    auto& validate = opt.validate;
    auto& isolateTest = opt.isolateTest;
    auto& ssaoTest = opt.ssaoTest;
    auto& orbitDistanceScale = opt.orbitDistanceScale;
    auto& orbitPitch = opt.orbitPitch;
    auto& hudFontSize = opt.hudFontSize;
    auto& pickX = opt.pickX;
    auto& pickY = opt.pickY;
    auto& profileLogPath = opt.profileLogPath;
    auto& pbrRoughness = opt.pbrRoughness;
    auto& pbrMetalness = opt.pbrMetalness;
    auto& displayMode = opt.displayMode;
    auto& backgroundColor = opt.backgroundColor;
    auto& lightDirection = opt.lightDirection;
    auto& lightIntensity = opt.lightIntensity;
    auto& switchToPath = opt.switchToPath;
    auto& switchAfterSec = opt.switchAfterSec;
    auto& selectName = opt.selectName;
    auto& selectNameTest = opt.selectNameTest;
    auto& selectNodeId = opt.selectNodeId;
    auto& selectNodeTest = opt.selectNodeTest;
    auto& sceneGraphTest = opt.sceneGraphTest;
    auto& nodeOpsTest = opt.nodeOpsTest;
    auto& hideNodeId = opt.hideNodeId;
    auto& isolateNodeId = opt.isolateNodeId;
    auto& vramBudgetMb = opt.vramBudgetMb;
    auto& vramBudgetAuto = opt.vramBudgetAuto;
    auto& offscreenTargets = opt.offscreenTargets;
    auto& depthPrepass = opt.depthPrepass;
    auto& hardMaxActive = opt.hardMaxActive;
    auto& costBudget = opt.costBudget;
    auto& costCap = opt.costCap;
    auto& mrtEnabled = opt.mrtEnabled;
    auto& instancePoolSlots = opt.instancePoolSlots;
    auto& chunkLoadBudget = opt.chunkLoadBudget;
    auto& instResidencyTest = opt.instResidencyTest;
    auto& geomResidencyTest = opt.geomResidencyTest;
    auto& geomSlabSlots = opt.geomSlabSlots;
    auto& geomSlabChunkGeoms = opt.geomSlabChunkGeoms;
    auto& hizRetest = opt.hizRetest;
    auto& hizRetestMax = opt.hizRetestMax;
    auto& hizRescue = opt.hizRescue;
    auto& offscreen = opt.offscreen;
    auto& deferUpload = opt.deferUpload;
    auto& hudPinned = opt.hudPinned;
    auto& occlusionRescueFrames = opt.occlusionRescueFrames;
    auto& evictCooldownFrames = opt.evictCooldownFrames;
    auto& taaEnabled = opt.taaEnabled;
    using viewer::halton;
    int taaFrameIndex = 0;
    float taaPrevJitterUv[2] = {0.0f, 0.0f};
    // Absolute path of the executable dir; models are scanned relative to the
    // executable location, so nothing depends on the current working
    // directory. Asset root candidates cover every output layout: bin/
    // (shipped runtime, exe two levels below the repo root is one level
    // above it), build/Release (in-tree run), and a portable exeDir/assets.
    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    app.exeDir = std::filesystem::path(exePath).parent_path().string();
    const std::string& exeDir = app.exeDir;
    std::string& repoAssets = app.repoAssets;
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
        const std::string converted = app.convertFbx(absInput);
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
    auto& model = app.model;
    std::string errorText;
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

    osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
    traits->x = 60;
    traits->y = 60;
    traits->width = width;
    traits->height = height;
    // --offscreen: pbuffer context, no visible window (CI / background tests).
    traits->pbuffer = offscreen;
    traits->windowDecoration = !offscreen;
    traits->doubleBuffer = true;
    traits->vsync = false;
    traits->glContextVersion = "4.6";
    traits->glContextFlags = 0x02;          // WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB
    traits->glContextProfileMask = 0x01;    // WGL_CONTEXT_CORE_PROFILE_BIT_ARB
    traits->depth = 24;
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

    osg::ref_ptr<osg::GraphicsContext> gc =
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
    app.g = gpu::gl(ri);
    auto*& g = app.g;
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

    // Multisample antialiasing (roadmap P0, round 34). The window may have
    // been created with N samples; query what the driver actually granted.
    // The depth-dependent subsystems are single-sample by contract:
    //   Hi-Z  - blits the default framebuffer's depth into the pyramid;
    //   FrameHash - glReadPixels of multisampled depth is not comparable.
    // Rather than silently degrade, both are switched off with a message when
    // MSAA is really active (the flags stay usable without --msaa).
    auto& grantedSamples = app.grantedSamples;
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

    // --- ImGui: Win32 backend hooked into the OSG-created window -------------
    auto& hwnd = app.hwnd;
    if (osgViewer::GraphicsWindowWin32* win32 =
            dynamic_cast<osgViewer::GraphicsWindowWin32*>(gc.get()))
    {
        hwnd = win32->getHWND();
    }
    auto& hudReady = app.hudReady;
    // --offscreen has no visible window and no input pump: skip the HUD
    // entirely (its Win32 backend also expects the window proc chain).
    if (hwnd && !offscreen)
    {
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO& io = ImGui::GetIO();
        io.IniFilename = nullptr; // keep the working dir clean
        const std::string fontPath = exeDir + "/fonts/simsun.ttc";
        // Chinese glyph ranges so the HUD can display its own labels and file
        // names in Chinese; the font is the system SimSun copied as an asset.
        static const ImWchar ranges[] = {
            0x0020, 0x00FF, // ASCII + Latin-1
            0x2000, 0x206F, // general punctuation
            0x3000, 0x30FF, // CJK punctuation + kana (fwd compat)
            0x4E00, 0x9FFF, // CJK unified ideographs
            0xFF00, 0xFFEF, // fullwidth forms
            0,
        };
        if (std::filesystem::exists(fontPath))
            io.Fonts->AddFontFromFileTTF(fontPath.c_str(), hudFontSize, nullptr, ranges);
        else
            io.Fonts->AddFontDefault();
        ImGui_ImplWin32_Init(hwnd);
        ImGui_ImplOpenGL3_Init("#version 460");
        g_prevWndProc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(viewerWndProc)));
        hudReady = true;
        std::printf("[fvm_viewer] ImGui HUD ready (font: %s)\n",
                    std::filesystem::exists(fontPath) ? "SimSun" : "default");
    }
    else
    {
        std::printf("[fvm_viewer] not a Win32 window; HUD disabled\n");
    }

    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_LESS);

    // Backface culling is safe when the converter unified triangle winding
    // against the shading normals AND the scene has no mirrored instances
    // (a negative scale flips the screen-space winding of the shared
    // geometry, which one per-scene GL cull mode cannot express).
    // --no-backface always wins, for A/B benchmarking.
    auto& backfaceCulling = app.backfaceCulling;
    // Lazy model-linked objects: with no model at startup they stay null and
    // the Files panel drives the first loadModel(), which builds everything.
    if (model.instanceCount() > 0)
        app.updateCullState(model);

    auto& pipeline = app.pipeline;
    auto& scheduler = app.scheduler;
    auto& properties = app.properties;
    // Sustained active-set cost cap (instance-equivalent units). Derived from
    // the measured GPU draw time: grows while the frame has headroom, shrinks
    // when the draw leaves the target-fps deadzone. 0 = recompute on the next
    // frame (model reload).
    auto& activeCostCap = app.activeCostCap;
    // Shared by CLI startup and the deferred HUD model load; previously the
    // same six lines existed twice and the second copy forgot a setter.

    if (model.instanceCount() > 0 && !app.createModelObjects(&errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pipeline init failed: %s\n",
                     errorText.empty() ? "(no message)" : errorText.c_str());
        pauseIfInteractive();
        return 5;
    }
    app.applyVramBudget(g);

    // One config snapshot reconfigures every module. No per-frame setters and
    // no duplicated setup at the model-load site below.
    featureConnections.push_back(bus.configChanged.connect(
        [&app](const viewer::FeatureConfig& cfg) { app.applyFeatureConfig(cfg); }));
    featureConnections.push_back(bus.gpuSample.connect(
        [&](const viewer::GpuSampleEvent& e) { budgetController.onGpuSample(e); }));
    featureConnections.push_back(bus.cameraJump.connect(
        [&]() { budgetController.onCameraJump(); }));
    bus.configChanged.emit(features);

    // Pick target is model-independent (an FBO), so it is created up front
    // even for an empty start.
    auto& pickTarget = app.pickTarget;
    if (!pickTarget.initialize(g, width, height, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pick target failed: %s\n", errorText.c_str());
        pauseIfInteractive();
        return 6;
    }

    app.center = {
        (model.header().min[0] + model.header().max[0]) * 0.5f,
        (model.header().min[1] + model.header().max[1]) * 0.5f,
        (model.header().min[2] + model.header().max[2]) * 0.5f
    };
    const auto& center = app.center;
    // Mutable: an empty start has radius 0, and loadModel() (HUD click)
    // refocuses the camera and recomputes these so the far plane covers the
    // newly loaded model. Keeping them const left far=100 and culled it away
    // (visible=0 after a click, while a command-line load showed everything).
    float& radius = app.radius;
    radius = 0.5f * std::sqrt(
        (model.header().max[0] - model.header().min[0]) * (model.header().max[0] - model.header().min[0]) +
        (model.header().max[1] - model.header().min[1]) * (model.header().max[1] - model.header().min[1]) +
        (model.header().max[2] - model.header().min[2]) * (model.header().max[2] - model.header().min[2]));

    auto& camera = app.camera;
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
    float& minDistance = app.minDistance;
    minDistance = std::max(radius * 0.01f, 0.001f);
    // Bounds-center refocus target: F snaps the orbit pivot back to the
    // loaded model's center at the default framing distance (pan can carry
    // the camera far away, and loadModel() keeps these in sync on reload).
    auto& modelCenter = app.modelCenter;
    modelCenter = center;
    float& modelDefaultDistance = app.modelDefaultDistance;
    modelDefaultDistance = camera.distance;
    auto& selectedId = app.selectedId;
    // Multi-select (roadmap P1): one uint per instance, uploaded on change.
    // selectedId remains "last picked" for the property panel/HUD; the mask
    // is the multi-selection truth used for the tint and isolate mode.
    auto& selectionMask = app.selectionMask;
    auto& selectionCount = app.selectionCount;
    auto& isolateMode = app.isolateMode;
    // Ctrl held when the current press started: click toggles membership
    // instead of replacing the set (captured at PUSH because the release
    // event may arrive with different modifiers).
    auto& pressAdditive = app.pressAdditive;
    auto& dragging = app.dragging;
    // Button held when the drag started (OSG button mask). MMB drag pans,
    // everything else orbits. A LEFT press sets the orbit centre at the
    // pressed point; only a completed click (press+release within 3 px)
    // commits the selection highlight, so drags never touch it.
    auto& dragButtonMask = app.dragButtonMask;
    auto& lastX = app.lastX;
    auto& lastY = app.lastY;
    auto& pressX = app.pressX;
    auto& pressY = app.pressY;
    auto& gestureMoved = app.gestureMoved;
    // Instance encoded+1 under the press point (0 = miss). Committed as the
    // selection on RELEASE only when the gesture was a click.
    auto& pressEncoded = app.pressEncoded;
    // Shift+LMB drag rectangle selection (CPU projected AABB centers).
    auto& boxSelecting = app.boxSelecting;
    auto& boxAdditive = app.boxAdditive;
    auto& boxX0 = app.boxX0;
    auto& boxY0 = app.boxY0;
    auto& boxX1 = app.boxX1;
    auto& boxY1 = app.boxY1;
    auto& done = app.done;
    // Non-zero when a headless gate (--validate / --pick-test) fails, so
    // scripts and CI can trust the exit status instead of scraping text.
    auto& exitCode = app.exitCode;

    // Cached for the Statistics panel. Mutable because the modelLoaded slot
    // recomputes it after a HUD reload (a const copy used to go stale).
    auto& modelStats = app.modelStats;
    modelStats = computeModelStats(model);

    // All adaptive-budget state now lives in BudgetController; the frame loop
    // only feeds it GPU samples and reads the budget back. Interaction timing
    // stays here because it belongs to input, not to the controller.
    auto& lastInputTime = app.lastInputTime;
    constexpr int kInteractiveMs = 300;
    // Alternating-frame counter for the Hi-Z frame-budget slicing below.
    auto& hizSliceCounter = app.hizSliceCounter;


    // UI-facing events: producers (pick, HUD reload, conversion poll) emit
    // and slots wired further down react. Single-threaded by design; the
    // whole viewer loop runs on the main thread.
    auto& modelLoaded = app.modelLoaded;
    auto& conversionFinished = app.conversionFinished;
    auto& instancePicked = app.instancePicked;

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
    app.events = window ? window->getEventQueue() : nullptr;
    auto*& events = app.events;


    // --- Model reload / conversion (HUD file list) ---------------------------
    auto& fvmFiles = app.fvmFiles;
    auto& fbxFiles = app.fbxFiles;
    app.refreshFileLists();

    auto& convertJob = app.convertJob;

    // Reload the pipeline against a different file. Everything that holds a
    // model reference is rebuilt in dependency order.

    const auto benchStart = std::chrono::high_resolution_clock::now();
    auto& frameTimes = app.frameTimes;
    auto& frameIndex = app.frameIndex;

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
    auto& lastFrameVisible = app.lastFrameVisible;
    auto& hudAccum = app.hudAccum;
    // HUD draw-data vertex count of the last built ImGui frame (0 = no
    // visible windows); printed by the 1 Hz summary for diagnosis.
    auto& lastImGuiVtx = app.lastImGuiVtx;
    // Hoisted out of the frame loop so the validation pass can replay the
    // last camera setup.
    auto& view = app.view;
    auto& proj = app.proj;
    auto& viewProj = app.viewProj;
    auto& frustum = app.frustum;
    auto& eyePos = app.eyePos;
    eyePos = center;
    // Scratch buffer for the per-frame tile-visibility poll: the scheduler
    // copies the data, so one buffer serves every frame.
    std::vector<uint8_t> tileMask;
    // Scratch buffer for the IO-pending hint (cost model: instance chunks
    // not resident). Filled only in cost-weighted mode.
    std::vector<uint8_t> tileIoPending;

    // Number of completed profiled frames (one endFrame() per iteration).
    auto& profileFrames = app.profileFrames;

    // Slot wiring. The Connection handles sit in main's scope so they live
    // for the whole program duration; an earlier scope exit would RAII-
    // disconnect the slots while the frame loop still needs them.
    fvm::Connection connModelLoaded = modelLoaded.connect([&](const std::string&) {
        // Recompute the cached triangle count for the newly loaded model and
        // clear counters that still describe the previous frame/model.
        modelStats = computeModelStats(model);
        lastFrameVisible = 0;
    });
    // HUD clicks must not rebuild the GPU pipeline inline: doing GL work in
    // the middle of ImGui's frame construction stalls the window (the old
    // "select an FVM and it freezes" bug). Instead the click only publishes
    // a path; the frame loop consumes it at a safe point below, before any
    // drawing, so the load never interleaves with ImGui/OSG state.
    auto& loadRequestMutex = app.loadRequestMutex;
    auto& loadRequestPath = app.loadRequestPath;
    // The request slot is drained at the top of the frame, so testing
    // loadRequestPath.empty() in the HUD (drawn later that same frame) always
    // saw an empty string and the "loading" hint never appeared. Keep a
    // separate latch that is set when the request is queued and cleared only
    // after loadModel has finished, so the user gets visible feedback.
    auto& loadInProgress = app.loadInProgress;
    auto& loadArmed = app.loadArmed; // request has spent one frame showing the hint
    auto& clearLoadLatchNextFrame = app.clearLoadLatchNextFrame;

    fvm::Connection connConversionFinished = conversionFinished.connect([&]() {
        // The poll block only reports completion; the output path travels
        // through the captured convertJob, which is why the signal carries
        // no arguments.
        app.refreshFileLists();
        app.requestModelLoad(convertJob.outputPath);
    });
    fvm::Connection connInstancePicked = instancePicked.connect([&](uint32_t id) {
        printProperties(*properties, id);
    });

    if (!profileLogPath.empty())
        fvm::profile::enableFrameLog(true);

    // --switch-to test hook: after the delay, queue the model through the
    // exact same path the HUD Selectable click uses (requestModelLoad), so a
    // headless run validates click-to-load timing without GUI input.
    bool switchTriggered = false;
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
                app.requestModelLoad(switchToPath);
            }
        }
        const auto frameStart = std::chrono::high_resolution_clock::now();
        {
            FVM_SCOPED_TIMER("events");
            app.processEvents();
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
                    app.takeLoadRequest();       // frame 2: drain and load
                    app.loadModel(requested);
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
            // TAA Halton jitter (default off): jitter projection, un-jitter in TAA resolve.
            float taaJitterUv[2] = {0.0f, 0.0f};
            if (taaEnabled && width > 0 && height > 0) {
                const int ji = (taaFrameIndex % 8) + 1;
                const float jx = halton(ji, 2) - 0.5f;
                const float jy = halton(ji, 3) - 0.5f;
                taaJitterUv[0] = jx / (float)width;
                taaJitterUv[1] = jy / (float)height;
                proj[8] += 2.0f * taaJitterUv[0];   // NDC x offset
                proj[9] += 2.0f * taaJitterUv[1];   // NDC y offset
            }
            // vp = proj * view (column-major)
            for (int c = 0; c < 4; ++c) for (int r = 0; r < 4; ++r)
                viewProj[c*4+r] = proj[0*4+r]*view[c*4+0] + proj[1*4+r]*view[c*4+1] + proj[2*4+r]*view[c*4+2] + proj[3*4+r]*view[c*4+3];
            glm::mat4 vpMat(1.0f);
            std::memcpy(&vpMat[0][0], viewProj, sizeof(float) * 16);
            viewer::buildFrustum(vpMat, frustum);
            if (pipeline) pipeline->setTaaJitter(taaJitterUv[0], taaJitterUv[1], taaPrevJitterUv[0], taaPrevJitterUv[1]);
            taaPrevJitterUv[0] = taaJitterUv[0]; taaPrevJitterUv[1] = taaJitterUv[1]; ++taaFrameIndex;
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
            scheduler->setViewProjection(viewProj, width, height);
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
                    scheduler->setTileOcclusionMask(&tileMask);
            }
        }

        ::glViewport(0, 0, width, height);
        ::glClearColor(backgroundColor.x, backgroundColor.y, backgroundColor.z, 1.0f);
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
                snapshot.activeCost = scheduler->activeCost();
                schedTelemetry.log(frame, budgetController, snapshot);
            }

            {
                FVM_SCOPED_TIMER("render");
                const gpu::Pipeline::PbrStyle pbr{pbrRoughness, pbrMetalness};
                pipeline->setLighting(lightDirection, lightIntensity);
                // Cross-module residency priority: instance chunk loading
                // follows the scheduler's tile order (screen priority).
                pipeline->setTileLoadPriority(&scheduler->tilePriorities());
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
                    pipeline->updateHiZ(g, width, height, eyeArr);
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

        app.drawHud();

        {
            FVM_SCOPED_TIMER("swap");
            if (features.is(viewer::Feature::Present)) gc->swapBuffers();
        }

        const double frameMs = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - frameStart).count();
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
            // cost-weighted mode consumes it, so skip the O(T) probe otherwise.
            if (scheduler && costBudget)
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
        if (scheduler)
        {
            if (!costCap || allTiles)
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
                        if (controllerMs > capShrinkMs)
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
                            activeCostCap = std::min(activeCostCap,
                                std::max(static_cast<double>(activeCost), sustainable));
                        }
                        else if (controllerMs < capGrowMs)
                        {
                            // Calibrated growth: scale the working set by the
                            // measured headroom ratio instead of a fixed 3%
                            // per frame, clamped to [3%, 25%] so one
                            // optimistic sample cannot overshoot.
                            const double ratio = capGrowMs / std::max(controllerMs, 1e-3);
                            const double sustainable = activeCost > 0
                                ? static_cast<double>(activeCost) * ratio
                                : static_cast<double>(activeCostCap);
                            activeCostCap = std::clamp(
                                sustainable,
                                static_cast<double>(activeCostCap) * 1.03,
                                static_cast<double>(activeCostCap) * 1.25);
                        }
                    }
                    activeCostCap = std::min(activeCostCap, static_cast<double>(totalCost));
                    activeCostCap = std::max(activeCostCap, 1024.0);
                    scheduler->setActiveCostCap(static_cast<size_t>(activeCostCap));
                }
                else
                {
                    scheduler->setActiveCostCap(0);
                }
            }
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

    app.printFrameHashAndSummary();
    app.runHeadlessTests();

    if (hudReady)
    {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        if (g_prevWndProc && hwnd)
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_prevWndProc));
    }
    pickTarget.destroy(g);
    if (pipeline) pipeline->release(g);   // null when no model was ever loaded
    if (convertJob.active)
    {
        TerminateProcess(convertJob.pi.hProcess, 1);
        CloseHandle(convertJob.pi.hProcess);
        CloseHandle(convertJob.pi.hThread);
    }

    return exitCode;
}
