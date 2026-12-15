// Application state and behavior extracted from main.cpp's giant lambda web.
// Fields keep the historical local names so moved method bodies stay verbatim;
// main() binds reference aliases to the fields it still drives directly
// (OSG setup, frame-loop skeleton). CliOptions is the base class so option
// fields (allTiles, validate, ...) resolve by bare name in method bodies.
#pragma once

#include "budget_controller.h"
#include "cli_options.h"
#include "feature_bus.h"
#include "features.h"
#include "fvm_format.h"
#include "model_stats.h"
#include "pick_target.h"
#include "pipeline.h"
#include "progressive_scheduler.h"
#include "property_query.h"
#include "signals.h"
#include "telemetry.h"
#include "viewer_common.h"
#include "viewer_util.h"

#include <osg/GraphicsContext>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace osgGA { class EventQueue; }

namespace viewer {

// Halton sequence (TAA jitter), formerly a lambda in main().
inline float halton(int index, int base)
{
    float f = 1.0f, r = 0.0f;
    int i = index;
    while (i > 0) { f /= static_cast<float>(base); r += f * static_cast<float>(i % base); i /= base; }
    return r;
}

} // namespace viewer

// Hierarchy grouping types (formerly local to main()).
struct HNode {
    std::map<std::string, HNode> kids;
    std::vector<uint32_t> ids; // instances at/under this node (for selection)
};
struct SceneNode {
    int parent = -1;
    std::string name;
    std::string path;
    std::vector<uint32_t> instanceIds; // subtree instances
    std::vector<int> children;
};
struct SceneGraph {
    std::vector<SceneNode> nodes; // stable DFS ids
    int root = -1;
    int nodeForInstance(const std::vector<int>& instToNode, uint32_t inst) const {
        return (inst < instToNode.size()) ? instToNode[inst] : -1;
    }
};

namespace viewer {

struct ViewerApp : CliOptions
{
    // Mutable: the Win32 window can be resized; processEvents() updates them
    // from the RESIZE event and every per-frame size (viewport, camera
    // aspect, pick projection, render targets) follows.
    int width = 1280;
    int height = 720;
    // Free-fly keys held (WASD along the view basis, E/C along world up).
    bool keyForward = false, keyBack = false, keyLeft = false, keyRight = false;
    bool keyUp = false, keyDown = false;

    FeatureConfig features;
    FeatureBus bus;
    BudgetController budgetController;
    ScheduleTelemetry schedTelemetry;
    std::vector<fvm::Connection> featureConnections;
    int taaFrameIndex = 0;
    float taaPrevJitterUv[2] = {0.0f, 0.0f};

    std::string exeDir;
    std::string repoAssets;

    fvm::Model model;
    std::string errorText;

    osg::GLExtensions* g = nullptr;
    HWND hwnd = nullptr;
    bool hudReady = false;
    bool backfaceCulling = false;

    std::unique_ptr<gpu::Pipeline> pipeline;
    std::unique_ptr<gpu::ProgressiveScheduler> scheduler;
    std::unique_ptr<gpu::PropertyQuery> properties;
    double activeCostCap = 0.0;
    // Working-set controller state (instance-cap controller, the legacy
    // cost-cap fallback, and --render-scale auto). Members instead of
    // function-local statics in run(): a new model must not inherit the
    // previous model's cap or its stale frame-time window (a model switch
    // used to start the new model at the old cap, then shrink it 15% per
    // controller step because the load stall sat in the p90 window).
    std::vector<double> instCapSamples;
    std::vector<double> instCapStamps;
    size_t instCapValue = 0;
    double instCapLastDecisionMs = -1e9;
    int costCapOverTargetSamples = 0;
    uint64_t costCapGrowLockFrame = 0;
    double renderScaleHistory[16] = {};
    int renderScaleHistPos = 0;
    int renderScaleHistCount = 0;
    std::chrono::steady_clock::time_point renderScaleLastChange =
        std::chrono::steady_clock::now() - std::chrono::seconds(10);
    double renderScaleCooldownMs = 0.0;
    double renderScalePidIntegral = 0.0;
    double renderScalePidPrevError = 0.0;
    // VRAM budget policy state: the over-budget branch disables Hi-Z/SSAO and
    // caps maxActive; these remember the pre-policy values so a later model
    // that fits the budget restores them instead of inheriting the cap.
    bool vramPolicyApplied = false;
    bool vramPrevHiz = true;
    bool vramPrevSsao = false;
    size_t vramPrevMaxActive = 0;

    gpu::PickTarget pickTarget;

    vec3 center{0.0f, 0.0f, 0.0f};
    float radius = 0.5f;
    OrbitCamera camera;
    float minDistance = 0.001f;
    vec3 modelCenter{0.0f, 0.0f, 0.0f};
    float modelDefaultDistance = 10.0f;
    uint32_t selectedId = 0xffffffffu;
    std::vector<uint32_t> selectionMask;
    size_t selectionCount = 0;
    bool isolateMode = false;

    ModelStats modelStats;
    std::chrono::steady_clock::time_point lastInputTime = std::chrono::steady_clock::now();
    int hizSliceCounter = 0;

    std::vector<ModelEntry> fvmFiles;
    std::vector<ModelEntry> fbxFiles;
    ConvertJob convertJob;

    std::mutex loadRequestMutex;
    std::string loadRequestPath;
    std::atomic<bool> loadInProgress{false};
    bool loadArmed = false;
    bool clearLoadLatchNextFrame = false;

    fvm::Signal<const std::string&> modelLoaded;
    fvm::Signal<> conversionFinished;
    fvm::Signal<uint32_t> instancePicked;
    // Decoupling signals: producers emit, connectSlots() subscribes.
    // selectionChanged -> mask upload + isolate flag applied to the pipeline.
    fvm::Signal<> selectionChanged;
    // instanceVisibilityChanged -> pipeline->setVisible for one instance.
    fvm::Signal<uint32_t, bool> instanceVisibilityChanged;
    // modelLoadRequested -> deferred load queue (requestModelLoad).
    fvm::Signal<std::string> modelLoadRequested;
    std::vector<fvm::Connection> _slotConnections;

    // --- selection / hierarchy (app_selection.cpp) ---
    void selectInstance(uint32_t id, bool additive);
    std::map<std::string, std::vector<uint32_t>> buildNameGroups(int depth);
    HNode buildHierarchy();
    SceneGraph buildSceneGraph(std::vector<int>* outInstToNode);
    // Applies --select-node-id before the run loop (the CLI node tests run
    // after it), so scheduling/visibility can be benchmarked with a selection.
    void applyPendingSelection();
    size_t selectByName(const std::string& needle, bool additive);
    // Exact pixel box selection: renders the id buffer for the rectangle and
    // selects every instance with a visible pixel (falls back to the
    // projected-center approximation when the rectangle is too large or the
    // pick target cannot be resized). Returns the number of newly selected.
    size_t selectBox(int x0, int y0, int x1, int y1, bool additive);
    // Renders the w x h id buffer for the pixel rectangle and returns the
    // unique instance ids. False when the rectangle is out of range.
    bool pickRegion(int x0, int y0, int x1, int y1, std::vector<uint32_t>* outIds);

    // --- input (app_input.cpp) ---
    bool pickAt(int px, int py, uint32_t* outEncoded = nullptr,
                float* outDepth = nullptr, bool commitSelection = true);
    void processEvents();

    // Input gesture state (formerly main() locals).
    bool pressAdditive = false;
    bool dragging = false;
    unsigned dragButtonMask = 0;
    float lastX = 0.0f, lastY = 0.0f;
    float pressX = 0.0f, pressY = 0.0f;
    bool gestureMoved = false;
    uint32_t pressEncoded = 0;
    bool boxSelecting = false;
    bool boxAdditive = false;
    float boxX0 = 0.0f, boxY0 = 0.0f, boxX1 = 0.0f, boxY1 = 0.0f;
    bool done = false;
    int exitCode = 0;
    osgGA::EventQueue* events = nullptr;
    std::string convertFbx(const std::string& fbxPath);
    void updateCullState(const fvm::Model& m);
    bool createModelObjects(std::string* err);
    void applyVramBudget(osg::GLExtensions* gl);
    void applyFeatureConfig(const FeatureConfig& cfg);
    void refreshFileLists();
    void startConvert(const ModelEntry& entry);
    bool loadModel(const std::string& path);
    void requestModelLoad(const std::string& path);
    std::string takeLoadRequest();

    // Signal slot wiring (viewer_app.cpp): all subscriptions live here so
    // producers (input/HUD/lifecycle) never call each other directly.
    void connectSlots();
    void refitCameraToModel();
    void resetSelectionForModel();

    // --- hud (app_hud.cpp) ---
    void drawHud();
    void drawStatisticsPanel();
    void drawLoadPanel();
    void drawHierarchyPanel();
    void drawSceneGraphPanel();
    void runLodProbe();

    // --- frame hash + exit summary + headless tests (app_tests.cpp) ---
    void printFrameHashAndSummary();
    void runHeadlessTests();
    void testPick();
    void testBoxSelect();
    void testValidate();
    void testIsolate();
    void testNodeOps();
    void testSsao();
    void testSelectName();
    void testInstanceResidency();
    void testGeometryResidency();
    void testSceneGraph();

    // --- lifecycle (main.cpp): initialize() builds the window and pipeline,
    // run() is the frame loop; initialize() dispatches to one method per
    // startup phase ---
    int initialize();
    void run();
    void locateAssetsAndDirs();
    int loadStartupModel();
    int createWindowAndGlContext();
    int checkMultisampleAndWarmShaders();
    void initializeHud();
    int initializePipeline();
    void frameCameraAndState();
    void connectAndProfile();

    // GL context created by initialize() and made current by run().
    osg::ref_ptr<osg::GraphicsContext> gc;

    // Frame-loop state shared with HUD/summary (formerly main() locals).
    std::vector<double> frameTimes;
    size_t frameIndex = 0;
    double hudAccum = 0.0;
    int lastImGuiVtx = 0;
    float view[16] = {};
    float proj[16] = {};
    float viewProj[16] = {};
    // Un-jittered viewProj for the scheduler (see the camera block in main.cpp).
    float schedulerViewProj[16] = {};
    float frustum[24] = {};
    vec3 eyePos{0.0f, 0.0f, 0.0f};
    uint64_t profileFrames = 0;
    uint32_t lastFrameVisible = 0;
    int grantedSamples = 1;
};

} // namespace viewer
