// Command-line options for fvm_viewer, extracted from main.cpp: one struct
// holds every option local, parseCliOptions fills it (feature switches go
// through the generated FeatureConfig parser in features.h). main() binds
// reference aliases with the historical local names, so the frame loop body
// stays unchanged while parsing lives in its own translation unit.
#pragma once

#include "features.h"
#include "pipeline.h"
#include "viewer_math.h"

#include <string>

namespace viewer {

struct CliOptions
{
    std::string modelPath;
    double benchmarkSeconds = 0.0;
    // Fixed-frame benchmark length: makes runs with frame-history state (TAA)
    // bitwise reproducible, which a time-based length cannot guarantee.
    int benchmarkFrames = 0;
    bool allTiles = false;
    bool pickTest = false;
    bool validate = false;
    bool isolateTest = false;
    bool ssaoTest = false;
    float orbitDistanceScale = 1.0f;
    float orbitPitch = 0.35f;
    float hudFontSize = 16.0f; // HUD text size in px (restored default)
    int pickX = 640, pickY = 360; // 1280x720 center (viewer window size)
    std::string profileLogPath;
    // PBR display shading (GGX + ACES + gamma-correct output in the fragment
    // shader). Roughness/metalness are global material overrides.
    float pbrRoughness = 0.45f;
    float pbrMetalness = 0.05f;
    // Display mode (roadmap P1): shaded / wireframe / monochrome. --display
    // edges is sugar for shaded + the feature-edge overlay.
    gpu::DisplayMode displayMode = gpu::DisplayMode::Shaded;
    // View controls (roadmap P2): background clear color and the PBR key
    // light. Defaults reproduce the historical hardcoded values exactly.
    vec3 backgroundColor = {0.055f, 0.065f, 0.085f};
    float lightDirection[3] = {0.45f, 0.8f, 0.35f};
    float lightIntensity = 2.6f;
    // Distance fog (roadmap P2). Disabled by default; --fog <start> <end>.
    bool fogEnabled = false;
    float fogStart = 50.0f;
    float fogEnd = 200.0f;
    float fogColor[3] = {0.055f, 0.065f, 0.085f};
    // Section plane (roadmap P2). Disabled by default; --clip-axis x|y|z
    // enables it, --clip-value sets the world coordinate, --clip-invert flips
    // which side is removed.
    bool clipEnabled = false;
    int clipAxis = 0;
    float clipValue = 0.0f;
    bool clipInvert = false;
    // Test hook: drive the exact same deferred HUD-click load path with a
    // real mouse omitted. After `--after` seconds the frame loop queues
    // `--switch-to <path>` through requestModelLoad(), so a headless/CI run
    // exercises click-to-load without depending on GUI input injection.
    std::string switchToPath;
    double switchAfterSec = -1.0;
    std::string selectName;
    // Environment IBL: default "studio" (a neutral procedural studio
    // environment with sky background). "none" restores the old procedural
    // SH ambient + solid clear color; the four presets and equirectangular
    // Radiance .hdr paths are available via --env / the HUD combo.
    std::string env = "studio";
    bool envBackground = true;
    bool selectNameTest = false;
    // --box-select-test x0 y0 x1 y1: exact rectangle pick, compared with the
    // point pick when the rectangle is a single pixel.
    bool boxSelectTest = false;
    int boxSelectTestX0 = 0, boxSelectTestY0 = 0;
    int boxSelectTestX1 = 0, boxSelectTestY1 = 0;
    int selectNodeId = -1;
    bool selectNodeTest = false;
    bool sceneGraphTest = false;
    bool nodeOpsTest = false;
    int hideNodeId = -1;
    int isolateNodeId = -1;
    int vramBudgetMb = 0; // 0 = unlimited
    bool vramBudgetAuto = false;
    bool offscreenTargets = true; // unified render path (default on; MRT/SSAO/frame-hash friendly)
    bool depthPrepass = false;
    bool hardMaxActive = false;
    bool costCap = true; // sustained active-set cap (default on; --no-cost-cap)
    bool capRotateTest = false;
    // Strategy B: when the frame budget forces the active-cost cap below the
    // current working set, evict the lowest-priority on-screen tiles so the
    // target frame rate is recovered (default). --no-cap-evict-visible keeps
    // visible tiles and only freezes the cap.
    bool capEvictVisible = true;
    // Secondary priority key: within a projected-area bucket, prefer tiles
    // whose projected center is closer to the screen center (default on).
    // --no-center-priority restores the pure area order.
    bool centerPriority = true;
    // Hi-Z proxy coverage weights the tile priority (default on).
    bool coveragePriority = true;
    // Coverage signal for the priority weight: post-cull drawn counts
    // (default) or the proxy-box approximation (--coverage-source proxy).
    bool coverageFromDrawn = true;
    // GTAO quality preset (slices x steps per slice).
    float ssaoIntensity = 1.0f; // AO blend strength (1 = full GTAO term)
    int ssaoSlices = 2;
    int ssaoSteps = 6;
    // Rank activation by area per cost instead of raw area. Under the cost
    // cap this is a greedy knapsack: S1 activates +71% more instances at the
    // same frame time, center coverage unchanged; cap-unbound models are
    // unaffected. --no-cost-order restores area-only ranking.
    bool costOrder = true;
    // Instance-unit working-set controller: instead of the cost cap, drive the
    // scheduler's hard instance cap from the measured p90 frame time over a
    // fixed window. The cost model is static and triangle-heavy, so its
    // equilibrium sat at 38.7k on S1 while this reaches 105-113k at 60 fps
    // (measured ceiling 80-90k by the instance sweep). --no-instance-cap-auto
    // restores the cost-cap controller.
    bool instanceCapAuto = true;
    // Selected tiles are activated first (default on; --no-select-priority
    // restores the plain priority walk).
    bool selectPriority = true;
    // Frames a tile stays visible after the Hi-Z mask last said so.
    uint32_t occlusionHoldFrames = 9;
    // Weighted blended OIT for the transparent pass (offscreen targets).
    bool oit = false;
    // Offscreen render scale (1 = native). Below 1 the scene targets shrink
    // and the result is upscaled at present; the HUD and picking stay native.
    // Directly reduces fragment cost (overdraw), at the cost of sharpness.
    float renderScale = 1.0f;
    // --render-scale auto: the frame-time controller picks the scale
    // (0.25..1.0) with hysteresis instead of a fixed value.
    bool renderScaleAuto = false;
    // Request culling while moving. Default off: the A/B shows no frame-time
    // gain on our assets (the cost cap already bounds the working set) and a
    // high multiplier starts skipping visible tiles.
    bool cullMoving = false;
    float cullMovingMult = 1.0f;
    // Central fraction used by the center-coverage statistic (0.5 = the
    // middle half of the screen).
    float centerCoverage = 0.5f;
    // Operator speed multipliers (HUD sliders; 1 = the historical speed).
    float panSpeed = 1.0f;
    float zoomSpeed = 1.0f;
    float moveSpeed = 1.0f;
    bool interactiveBudget = true; // frame-deadline interaction clamp (--no-interactive-budget)
    bool mrtEnabled = true; // normal+velocity MRT (TAA/SSAO consume it; --no-mrt via --no-taa)
    bool taaEnabled = true; // temporal AA on by default (--no-taa to disable)
    int instancePoolSlots = 0; // 0=all
    int chunkLoadBudget = 0;   // 0=unlimited
    bool instResidencyTest = false;
    bool geomResidencyTest = false;
    int geomSlabSlots = 0;      // 0=off (full buffers). >0 = real slab slot cap.
    int geomSlabChunkGeoms = 1; // geometries per slab chunk.
    bool hizRetest = false;
    int hizRetestMax = 0;
    // GPU two-pass occlusion rescue (opt-in): pass-1 depth rebuild, candidate
    // retest and a second draw of only the rescued instances.
    bool hizRescue = false;
    // Offscreen testing (pbuffer, no visible window, no HUD/input).
    bool offscreen = false;
    // Opt-in deferred cross-frame GL copy of instance chunk uploads.
    bool deferUpload = false;
    // HUD panels stay pinned (cannot be collapsed/hidden). Default on; the
    // HUD is the control surface and must remain visible after model loads.
    bool hudPinned = true;
    // Occlusion rescue for the scheduler's deferred set: 0 = off (mask only
    // reorders). N = a tile deferred for N updates is promoted regardless.
    int occlusionRescueFrames = 0;
    // Reactivation cooldown after a hard-cap eviction (updates).
    int evictCooldownFrames = 30;
};

// Parses argv into opt + features. Flags may appear anywhere; the first
// non-flag argument is the model path.
void parseCliOptions(int argc, char** argv, CliOptions& opt, FeatureConfig& features);

} // namespace viewer
