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

// X(name, defaultValue, enableArg, disableArg, valueArg, help)
#define FVM_VIEWER_FEATURES(X)                                                        \
    X(FrustumCulling,     true,  nullptr,         "--no-frustum",    nullptr,        "frustum culling") \
    X(HizOcclusion,       true,  "--gpu-hiz",     "--no-hiz",        nullptr,        "GPU Hi-Z occlusion") \
    X(LodClassification,  false, nullptr,         nullptr,           "--lod-px",     "LOD classification") \
    X(Streaming,          true,  nullptr,         nullptr,           nullptr,        "progressive streaming") \
    X(WorkingSetEviction, true,  nullptr,         "--no-eviction",   "--max-active", "working-set eviction") \
    X(AdaptiveBudget,     true,  "--adaptive-budget", "--fixed-budget", "--budget",  "median-filtered AIMD budget") \
    X(JumpBurst,          true,  nullptr,         "--no-jump-burst", nullptr,        "teleport burst") \
    X(TargetFpsBudget,    false, nullptr,         nullptr,           "--target-fps", "frame-time AIMD") \
    X(Telemetry,          false, "--motion-test", "--no-telemetry",  nullptr,        "[sched] motion telemetry") \
    X(FrameHash,          false, "--frame-hash",  nullptr,           nullptr,        "depth hash verification") \
    X(LodProbe,           false, "--lod-probe",   nullptr,           nullptr,        "LOD candidate report") \
    X(Hud,                true,  nullptr,         "--no-hud",        nullptr,        "ImGui HUD") \
    X(Present,            true,  nullptr,         "--no-present",    nullptr,        "buffer swap") \
    X(BackfaceCulling,    true,  nullptr,         "--no-backface",   nullptr,        "backface culling")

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
    std::string_view help;
};

inline constexpr std::array<FeatureInfo, static_cast<std::size_t>(Feature::Count)> kFeatureInfo = {{
#define FVM_X_INFO(name, def, on, off, value, help) \
    {Feature::name, def, argText(on), argText(off), argText(value), argText(help)},
    FVM_VIEWER_FEATURES(FVM_X_INFO)
#undef FVM_X_INFO
}};

struct FeatureConfig
{
    std::array<bool, static_cast<std::size_t>(Feature::Count)> enabled{};

    // Parameters owned by the corresponding feature. Kept in the config so a
    // configChanged signal can reconfigure every subsystem from one snapshot.
    float lodPx = 0.0f;
    std::size_t maxActive = 4000000;
    double targetFps = 0.0;
    std::size_t fixedBudget = 0; // non-zero pins the scheduler budget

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
    case Feature::WorkingSetEviction:
        cfg.maxActive = std::strtoull(text, nullptr, 10);
        cfg.set(feature, cfg.maxActive != 0);
        break;
    case Feature::TargetFpsBudget:
        cfg.targetFps = std::atof(text);
        cfg.set(feature, cfg.targetFps > 0.0);
        if (cfg.is(Feature::TargetFpsBudget))
            cfg.set(Feature::AdaptiveBudget, false);
        break;
    case Feature::AdaptiveBudget:
        cfg.fixedBudget = std::strtoull(text, nullptr, 10);
        cfg.set(Feature::AdaptiveBudget, false);
        cfg.set(Feature::JumpBurst, false);
        cfg.set(Feature::TargetFpsBudget, false);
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
            return true;
        }
        if (!info.disableArg.empty() && arg == info.disableArg)
        {
            cfg.set(info.feature, false);
            if (info.feature == Feature::WorkingSetEviction)
                cfg.maxActive = 0;
            if (info.feature == Feature::AdaptiveBudget)
                cfg.fixedBudget = 4096;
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
