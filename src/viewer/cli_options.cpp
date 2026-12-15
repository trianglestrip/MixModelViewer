#include "cli_options.h"
#include "viewer_common.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace viewer {

void parseCliOptions(int argc, char** argv, CliOptions& opt, FeatureConfig& features)
{
    for (int i = 1; i < argc; ++i)
    {
        // Generated switch parser first; only non-feature arguments remain.
        if (tryParseFeatureArg(argc, argv, i, features)) continue;
        const std::string arg = argv[i];
        if (arg == "--benchmark" && i + 1 < argc) opt.benchmarkSeconds = std::atof(argv[++i]);
        else if (arg == "--benchmark-frames" && i + 1 < argc) opt.benchmarkFrames = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--all-tiles") opt.allTiles = true;
        else if (arg == "--pick-test") opt.pickTest = true;
        else if (arg == "--validate") opt.validate = true;
        else if (arg == "--isolate-test") opt.isolateTest = true;
        else if (arg == "--ssao-test")
        {
            opt.ssaoTest = true;
            features.set(Feature::Ssao, true);
        }
        else if (arg == "--select-name" && i + 1 < argc)
            opt.selectName = argv[++i];
        else if (arg == "--env" && i + 1 < argc) opt.env = argv[++i];
        else if (arg == "--no-env-bg") opt.envBackground = false;
        else if (arg == "--env-bg") opt.envBackground = true;
        else if (arg == "--select-name-test") opt.selectNameTest = true;
        else if (arg == "--box-select-test" && i + 4 < argc)
        {
            opt.boxSelectTest = true;
            opt.boxSelectTestX0 = std::atoi(argv[++i]);
            opt.boxSelectTestY0 = std::atoi(argv[++i]);
            opt.boxSelectTestX1 = std::atoi(argv[++i]);
            opt.boxSelectTestY1 = std::atoi(argv[++i]);
        }
        else if (arg == "--select-node-id" && i + 1 < argc)
            opt.selectNodeId = std::atoi(argv[++i]);
        else if (arg == "--select-node-test") opt.selectNodeTest = true;
        else if (arg == "--scene-graph-test") opt.sceneGraphTest = true;
        else if (arg == "--node-ops-test") opt.nodeOpsTest = true;
        else if (arg == "--hide-node-id" && i + 1 < argc) opt.hideNodeId = std::atoi(argv[++i]);
        else if (arg == "--isolate-node-id" && i + 1 < argc) opt.isolateNodeId = std::atoi(argv[++i]);
        else if (arg == "--vram-budget-mb" && i + 1 < argc)
            opt.vramBudgetMb = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--vram-budget-auto") opt.vramBudgetAuto = true;
        else if (arg == "--offscreen-targets") opt.offscreenTargets = true;
        else if (arg == "--depth-prepass") opt.depthPrepass = true;
        else if (arg == "--hard-max-active") opt.hardMaxActive = true;
        else if (arg == "--no-interactive-budget") opt.interactiveBudget = false;
        else if (arg == "--interactive-budget") opt.interactiveBudget = true;
        else if (arg == "--cap-rotate-test") opt.capRotateTest = true;
        else if (arg == "--cap-evict-visible") opt.capEvictVisible = true;
        else if (arg == "--center-priority") opt.centerPriority = true;
        else if (arg == "--no-center-priority") opt.centerPriority = false;
        else if (arg == "--coverage-priority") opt.coveragePriority = true;
        else if (arg == "--no-coverage-priority") opt.coveragePriority = false;
        else if (arg == "--cost-order") opt.costOrder = true;
        else if (arg == "--no-cost-order") opt.costOrder = false;
        else if (arg == "--instance-cap-auto") opt.instanceCapAuto = true;
        else if (arg == "--no-instance-cap-auto") opt.instanceCapAuto = false;
        else if (arg == "--ssao-intensity" && i + 1 < argc) opt.ssaoIntensity = (float)std::atof(argv[++i]);
        else if (arg == "--ssao-slices" && i + 1 < argc) opt.ssaoSlices = std::atoi(argv[++i]);
        else if (arg == "--ssao-steps" && i + 1 < argc) opt.ssaoSteps = std::atoi(argv[++i]);
        else if (arg == "--coverage-source" && i + 1 < argc)
            opt.coverageFromDrawn = std::string(argv[++i]) == "drawn";
        else if (arg == "--select-priority") opt.selectPriority = true;
        else if (arg == "--no-select-priority") opt.selectPriority = false;
        else if (arg == "--occlusion-hold" && i + 1 < argc)
            opt.occlusionHoldFrames = (uint32_t)std::max(0, std::atoi(argv[++i]));
        else if (arg == "--oit") opt.oit = true;
        else if (arg == "--no-oit") opt.oit = false;
        else if (arg == "--render-scale" && i + 1 < argc)
        {
            const std::string value = argv[++i];
            if (value == "auto") opt.renderScaleAuto = true;
            else
            {
                opt.renderScale = std::clamp((float)std::atof(value.c_str()), 0.1f, 1.0f);
                opt.renderScaleAuto = false;
            }
        }
        else if (arg == "--adaptive-render-scale") opt.renderScaleAuto = true;
        else if (arg == "--cull-moving") opt.cullMoving = true;
        else if (arg == "--no-cull-moving") opt.cullMoving = false;
        else if (arg == "--cull-moving-mult" && i + 1 < argc) opt.cullMovingMult = (float)std::atof(argv[++i]);
        else if (arg == "--center-coverage" && i + 1 < argc) opt.centerCoverage = (float)std::atof(argv[++i]);
        else if (arg == "--no-cap-evict-visible") opt.capEvictVisible = false;
        else if (arg == "--no-cost-cap") opt.costCap = false;
        else if (arg == "--cost-cap") opt.costCap = true;
        else if (arg == "--mrt") { opt.mrtEnabled = true; opt.offscreenTargets = true; }
        else if (arg == "--instance-pool-slots" && i + 1 < argc) opt.instancePoolSlots = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--chunk-load-budget" && i + 1 < argc) opt.chunkLoadBudget = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--inst-residency-test") opt.instResidencyTest = true;
        else if (arg == "--geom-residency-test") opt.geomResidencyTest = true;
        else if (arg == "--geom-slab-slots" && i + 1 < argc) opt.geomSlabSlots = std::atoi(argv[++i]);
        else if (arg == "--geom-slab-chunk-geoms" && i + 1 < argc) opt.geomSlabChunkGeoms = std::max(1, std::atoi(argv[++i]));
        else if (arg == "--hiz-retest") opt.hizRetest = true;
        else if (arg == "--hiz-retest-max" && i + 1 < argc) opt.hizRetestMax = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--hiz-rescue") opt.hizRescue = true;
        else if (arg == "--defer-upload") opt.deferUpload = true;
        else if (arg == "--hud-pin") opt.hudPinned = true;
        else if (arg == "--no-hud-pin") opt.hudPinned = false;
        else if (arg == "--offscreen") opt.offscreen = true;
        else if (arg == "--occlusion-rescue" && i + 1 < argc)
            opt.occlusionRescueFrames = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--evict-cooldown" && i + 1 < argc)
            opt.evictCooldownFrames = std::max(0, std::atoi(argv[++i]));
        else if (arg == "--taa") { opt.taaEnabled = true; opt.mrtEnabled = true; opt.offscreenTargets = true; }
        else if (arg == "--no-taa") { opt.taaEnabled = false; }
        else if (arg == "--pbr-rough" && i + 1 < argc)
            opt.pbrRoughness = std::clamp(std::atof(argv[++i]), 0.0, 1.0);
        else if (arg == "--pbr-metal" && i + 1 < argc)
            opt.pbrMetalness = std::clamp(std::atof(argv[++i]), 0.0, 1.0);
        else if (arg == "--orbit-distance-scale" && i + 1 < argc)
            opt.orbitDistanceScale = static_cast<float>(std::atof(argv[++i]));
        else if (arg == "--orbit-pitch" && i + 1 < argc)
            // Same clamp the camera enforces; at exactly +/-90 deg the orbit
            // basis is degenerate (NaN).
            opt.orbitPitch = std::clamp(static_cast<float>(std::atof(argv[++i])),
                                        -kOrbitMaxPitch, kOrbitMaxPitch);
        else if (arg == "--hud-font-size" && i + 1 < argc)
            opt.hudFontSize = std::max(8.0f, std::min(32.0f, static_cast<float>(std::atof(argv[++i]))));
        else if (arg == "--pick-xy" && i + 2 < argc)
        {
            opt.pickX = std::atoi(argv[++i]);
            opt.pickY = std::atoi(argv[++i]);
        }
        else if (arg == "--profile-log" && i + 1 < argc)
        {
            // Per-frame zone timings are collected in memory and dumped as
            // CSV to this path when the viewer exits.
            opt.profileLogPath = argv[++i];
        }
        else if (arg == "--switch-to" && i + 1 < argc) opt.switchToPath = argv[++i];
        else if (arg == "--after" && i + 1 < argc) opt.switchAfterSec = std::atof(argv[++i]);
        else if (arg == "--display" && i + 1 < argc)
        {
            const std::string mode = argv[++i];
            if (mode == "wireframe") opt.displayMode = gpu::DisplayMode::Wireframe;
            else if (mode == "mono") opt.displayMode = gpu::DisplayMode::Mono;
            else if (mode == "edges")
            {
                opt.displayMode = gpu::DisplayMode::Shaded;
                features.set(Feature::Edges, true);
            }
            else opt.displayMode = gpu::DisplayMode::Shaded;
        }
        else if (arg == "--bg" && i + 3 < argc)
        {
            opt.backgroundColor = {static_cast<float>(std::atof(argv[++i])),
                                   static_cast<float>(std::atof(argv[++i])),
                                   static_cast<float>(std::atof(argv[++i]))};
        }
        else if (arg == "--light-dir" && i + 3 < argc)
        {
            opt.lightDirection[0] = static_cast<float>(std::atof(argv[++i]));
            opt.lightDirection[1] = static_cast<float>(std::atof(argv[++i]));
            opt.lightDirection[2] = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--light-intensity" && i + 1 < argc)
            opt.lightIntensity = static_cast<float>(std::atof(argv[++i]));
        else if (arg == "--fog" && i + 2 < argc)
        {
            opt.fogEnabled = true;
            opt.fogStart = static_cast<float>(std::atof(argv[++i]));
            opt.fogEnd = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--fog-color" && i + 3 < argc)
        {
            opt.fogColor[0] = static_cast<float>(std::atof(argv[++i]));
            opt.fogColor[1] = static_cast<float>(std::atof(argv[++i]));
            opt.fogColor[2] = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--no-fog") opt.fogEnabled = false;
        else if (arg == "--clip-axis" && i + 1 < argc)
        {
            const std::string axis = argv[++i];
            opt.clipEnabled = true;
            opt.clipAxis = (axis == "y" || axis == "Y") ? 1
                         : (axis == "z" || axis == "Z") ? 2 : 0;
        }
        else if (arg == "--clip-value" && i + 1 < argc)
        {
            opt.clipEnabled = true;
            opt.clipValue = static_cast<float>(std::atof(argv[++i]));
        }
        else if (arg == "--clip-invert") opt.clipInvert = true;
        else if (arg == "--no-clip") opt.clipEnabled = false;
        else if (!arg.empty() && arg[0] != '-')
        {
            // Positional: the model file (first one wins).
            if (opt.modelPath.empty()) opt.modelPath = arg;
        }
        else if (!arg.empty() && arg[0] == '-')
        {
            // Unknown flag, or a known flag whose value is missing (the
            // condition above requires i + 1 < argc). Surface it instead of
            // silently ignoring a typo that changes benchmark semantics.
            std::fprintf(stderr, "[cli] unknown option or missing value: %s\n", arg.c_str());
        }
    }
}

} // namespace viewer
