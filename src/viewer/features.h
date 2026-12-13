#pragma once

// Single source of truth for the viewer's optimization switches.
//
// Every optional optimization is declared exactly once in FVM_VIEWER_FEATURES.
// The X-macro generates the enum, the default config and the CLI metadata, so
// adding a new switch cannot leave a stale bool in main.cpp or a missing entry
// in the help text. Modules never read CLI arguments: they receive a
// FeatureConfig through the feature bus and enable/disable themselves.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdlib>
#include <string_view>

namespace viewer {

// X(name, defaultValue, enableArg, disableArg, valueArg)
#define FVM_VIEWER_FEATURES(X)                                                        \
    X(FrustumCulling,     true,  nullptr,         "--no-frustum",    nullptr) \
    X(HizOcclusion,       true,  "--gpu-hiz",     "--no-hiz",        nullptr) \
    X(LodClassification,  false, nullptr,         nullptr,           "--lod-px") \
    X(LodProxyDegrade,    true,  nullptr,         "--no-lod-proxy",  "--lod-proxy-px") \
    X(WorkingSetEviction, true,  nullptr,         "--no-eviction",   "--max-active") \
    X(AdaptiveBudget,     true,  "--adaptive-budget", "--fixed-budget", "--budget") \
    X(JumpBurst,          true,  nullptr,         "--no-jump-burst", nullptr) \
    X(TargetFpsBudget,    true,  nullptr,         "--no-target-fps", "--target-fps") \
    X(Telemetry,          false, "--motion-test", "--no-telemetry",  nullptr) \
    X(FrameHash,          false, "--frame-hash",  nullptr,           nullptr) \
    X(LodProbe,           false, "--lod-probe",   nullptr,           nullptr) \
    X(Hud,                true,  nullptr,         "--no-hud",        nullptr) \
    X(Present,            true,  nullptr,         "--no-present",    nullptr) \
    X(BackfaceCulling,    false, "--backface",    "--no-backface",   nullptr) \
    X(AlphaBlend,         true,  "--alpha-blend", "--no-alpha-blend", nullptr) \
    X(Edges,              false, "--edges",       "--no-edges",      nullptr) \
    X(Msaa,               false, "--msaa",        "--no-msaa",       "--msaa-samples") \
    X(Ssao,               true,  "--ssao",        "--no-ssao",       "--ssao-radius") \
    X(Ibl,                true,  "--ibl",         "--no-ibl",        nullptr) \
    X(CostBudget,         true,  "--cost-budget", "--no-cost-budget", nullptr)

enum class Feature : std::size_t
{
#define FVM_X_ENUM(name, ...) name,
    FVM_VIEWER_FEATURES(FVM_X_ENUM)
#undef FVM_X_ENUM
    Count
};

constexpr std::string_view argText(const char* s)
{
    return s ? std::string_view(s) : std::string_view();
}

struct FeatureInfo
{
    Feature feature;
    bool defaultValue;
    std::string_view enableArg;
    std::string_view disableArg;
    std::string_view valueArg;
};

inline constexpr std::array<FeatureInfo, static_cast<std::size_t>(Feature::Count)> kFeatureInfo = {{
#define FVM_X_INFO(name, def, on, off, value) \
    {Feature::name, def, argText(on), argText(off), argText(value)},
    FVM_VIEWER_FEATURES(FVM_X_INFO)
#undef FVM_X_INFO
}};

struct FeatureConfig
{
    std::array<bool, static_cast<std::size_t>(Feature::Count)> enabled{};

    // Parameters owned by the corresponding feature. Kept in the config so a
    // configChanged signal can reconfigure every subsystem from one snapshot.
    float lodPx = 0.0f;
    // Interaction-only LOD proxy threshold in projected pixels (feature
    // LodProxyDegrade); 0 disables the degrade for the run.
    // Interaction proxy threshold. Only active while the camera moves, so a
    // large value is a "navigation shell" (one box per instance) that keeps
    // huge scenes responsive; the resting image is always full detail.
    // Measured: S1 motion 2 px 8.25 ms, 32 px 2.72, 50 px 2.48, 200 px 2.41;
    // six-model matrix (S1/1M/310k/GNI/Hospital/Revit) -- 50 px is equal or
    // better than 32 px everywhere. 50 is the default.
    float lodProxyPx = 50.0f;
    std::size_t maxActive = 4000000;
    double targetFps = 60.0;
    std::size_t fixedBudget = 0; // non-zero pins the scheduler budget
    // MSAA sample count requested from the window's pixel format (feature
    // Msaa). 8x is the sweet spot for edge quality vs. memory on the
    // target GPUs; the driver may grant fewer samples.
    int msaaSamples = 8;
    // SSAO sampling radius in world units (feature Ssao).
    float ssaoRadius = 0.6f;
    // True when --backface/--no-backface was given: an explicit choice wins
    // over the automatic all-closed decision.
    bool backfaceExplicit = false;

    FeatureConfig()
    {
        for (std::size_t i = 0; i < enabled.size(); ++i)
            enabled[i] = kFeatureInfo[i].defaultValue;
    }

    bool is(Feature f) const { return enabled[static_cast<std::size_t>(f)]; }
    void set(Feature f, bool value) { enabled[static_cast<std::size_t>(f)] = value; }
};

inline void applyFeatureValue(Feature feature, const char* text, FeatureConfig& cfg)
{
    switch (feature)
    {
    case Feature::LodClassification:
        cfg.lodPx = std::max(0.0f, static_cast<float>(std::atof(text)));
        cfg.set(feature, cfg.lodPx > 0.0f);
        break;
    case Feature::LodProxyDegrade:
        cfg.lodProxyPx = std::max(0.0f, static_cast<float>(std::atof(text)));
        cfg.set(feature, cfg.lodProxyPx > 0.0f);
        break;
    case Feature::WorkingSetEviction:
        cfg.maxActive = std::strtoull(text, nullptr, 10);
        cfg.set(feature, cfg.maxActive != 0);
        break;
    case Feature::TargetFpsBudget:
        // Scales the GPU-draw AIMD deadzone; cooperates with AdaptiveBudget
        // instead of replacing it. 0 turns the feature off (fixed deadzone).
        cfg.targetFps = std::max(0.0, std::atof(text));
        cfg.set(feature, cfg.targetFps > 0.0);
        break;
    case Feature::AdaptiveBudget:
        cfg.fixedBudget = std::strtoull(text, nullptr, 10);
        cfg.set(Feature::AdaptiveBudget, false);
        cfg.set(Feature::JumpBurst, false);
        cfg.set(Feature::TargetFpsBudget, false);
        break;
    case Feature::Msaa:
        cfg.msaaSamples = std::clamp(static_cast<int>(std::atoi(text)), 2, 16);
        cfg.set(feature, true);
        break;
    case Feature::Ssao:
        cfg.ssaoRadius = std::max(0.01f, static_cast<float>(std::atof(text)));
        cfg.set(feature, true);
        break;
    default:
        break;
    }
}

// Returns true when argv[i] was a feature flag; consumes its value argument
// when present. Non-feature arguments (model path, benchmark length, camera
// knobs) stay in main.cpp and are parsed afterwards.
inline bool tryParseFeatureArg(int argc, char** argv, int& i, FeatureConfig& cfg)
{
    const std::string_view arg(argv[i]);
    for (const FeatureInfo& info : kFeatureInfo)
    {
        if (!info.enableArg.empty() && arg == info.enableArg)
        {
            cfg.set(info.feature, true);
            if (info.feature == Feature::BackfaceCulling) cfg.backfaceExplicit = true;
            // Re-enabling adaptive must also lift a previously pinned
            // budget, otherwise --fixed-budget --adaptive-budget would
            // silently stay pinned.
            if (info.feature == Feature::AdaptiveBudget)
                cfg.fixedBudget = 0;
            return true;
        }
        if (!info.disableArg.empty() && arg == info.disableArg)
        {
            cfg.set(info.feature, false);
            if (info.feature == Feature::BackfaceCulling) cfg.backfaceExplicit = true;
            if (info.feature == Feature::WorkingSetEviction)
                cfg.maxActive = 0;
            if (info.feature == Feature::AdaptiveBudget)
                cfg.fixedBudget = 4096;
            if (info.feature == Feature::TargetFpsBudget)
                cfg.targetFps = 0.0; // feature off -> fixed deadzone
            return true;
        }
    }
    for (const FeatureInfo& info : kFeatureInfo)
    {
        if (!info.valueArg.empty() && arg == info.valueArg && i + 1 < argc)
        {
            applyFeatureValue(info.feature, argv[++i], cfg);
            return true;
        }
    }
    return false;
}

} // namespace viewer
