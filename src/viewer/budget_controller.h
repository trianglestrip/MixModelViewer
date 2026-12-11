#pragma once

// Viewer-side adaptive scheduling budget, isolated from the frame loop.
//
// Inputs arrive only through feature-bus signals (GPU timer samples, camera
// jumps) plus one plain `interacting` flag derived from the input timestamp.
// The controller owns every piece of state the AIMD loop used to keep as
// locals in main.cpp: median window, cooldown, interaction clamp and burst.

#include "feature_bus.h"
#include "features.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace viewer {

class BudgetController
{
public:
    struct Config
    {
        std::size_t startBudget = 4096;
        std::size_t streamingCap = 8192;   // AIMD growth ceiling
        std::size_t budgetFloor = 1024;    // AIMD shrink floor
        // Fixed deadzone used when the target-fps feature is off; the
        // target-fps path recomputes both from 1000/fps (60 fps -> 13.0/10.5).
        double shrinkAboveMs = 13.0;
        double growBelowMs = 10.5;
        double interactiveFastMs = 7.0;
        double interactiveSlowMs = 12.0;
        std::size_t interactiveMin = 1024;
        std::size_t interactiveMax = 4096;
        int cooldownFrames = 8;
        int burstFrames = 60;
        int burstTailFrames = 15;
        std::size_t burstBudget = 32768;
        std::size_t medianWindow = 8;
    };

    explicit BudgetController(const Config& config = {}) : _cfg(config)
    {
        reset();
    }

    // Re-reads the switch snapshot. Never called from the frame loop.
    void configure(const FeatureConfig& features);

    // Frame-time-aware interaction clamp (derived from target fps when the
    // feature is on; falls back to the fixed config values otherwise).
    double interactiveFastMs() const { return _interactiveFastMs; }
    double interactiveSlowMs() const { return _interactiveSlowMs; }
    // Operators can A/B the interaction budget against the historical
    // draw-only deadzone. Default on; --no-interactive-budget restores it.
    void setInteractiveBudget(bool enabled) { _interactiveBudgetEnabled = enabled; }
    bool interactiveBudgetEnabled() const { return _interactiveBudgetEnabled; }

    // Model reload restarts the trajectory but keeps the chosen switches.
    void reset();

    // Signal slots.
    void onGpuSample(const GpuSampleEvent& sample);
    void onCameraJump();

    // Called once per frame after polling. Returns nothing: the caller reads
    // budgetFor(interacting) so telemetry reports the exact value applied.
    void update(bool interacting, bool complete);

    // Effective scheduler budget, including interaction clamp and burst ramp.
    std::size_t budgetFor(bool interacting) const;

    // Per-frame chunk load allowance shared by the residency pools (instance
    // chunks, geometry slab chunks). 0 = no limit. Only tightens when the GPU
    // cost is above the target deadzone, so normal operation keeps the old
    // unlimited behaviour and IO is sliced only when the frame needs it.
    std::uint32_t ioLoadBudgetFor(bool interacting) const;

    // Telemetry accessors.
    std::size_t rawBudget() const { return _schedBudget; }
    std::size_t interactiveBudget() const { return _interactiveBudget; }
    double controllerMs() const { return _controllerMs; }
    double lastSampleMs() const { return _lastSampleMs; }
    int burstFrames() const { return _burstFrames; }
    bool adaptiveEnabled() const { return _adaptive; }
    // True when the measured GPU cost is above the shrink threshold, i.e. the
    // frame is over the target deadzone. Subsystems that can be sliced (IO,
    // Hi-Z, re-sort, HUD) key their reduced cadence off this one signal.
    bool overDeadzone() const { return _controllerMs > 0.0 && _controllerMs > _shrinkAboveMs; }
    // Note: HUD frame slicing was tried and removed - the HUD is the user's
    // control surface and must stay visible under load. The budget steers
    // streaming/IO instead.
    // True when the AIMD deadzone is scaled from the target fps.
    bool targetFpsEnabled() const { return _targetFpsScaling && _targetFps > 0.0; }
    double targetFps() const { return _targetFps; }
    double shrinkAboveMs() const { return _shrinkAboveMs; }
    double growBelowMs() const { return _growBelowMs; }

private:
    void refreshMedian();
    void refreshInteractiveBudget();

    Config _cfg;
    bool _adaptive = true;
    bool _jumpBurst = true;
    // Target-fps scaling: the AIMD deadzone (not a separate controller) is
    // derived from cfg.targetFps when the feature is on.
    bool _targetFpsScaling = false;
    double _targetFps = 0.0;
    double _shrinkAboveMs = 13.0;
    double _growBelowMs = 10.5;
    // Interaction clamp endpoints. With target fps on, they follow the frame
    // deadline so an over-capable GPU (e.g. 12 ms draw at 60 fps) is not
    // mistaken for "no headroom" by the old fixed 7/12 ms window.
    double _interactiveFastMs = 7.0;
    double _interactiveSlowMs = 12.0;
    bool _interactiveBudgetEnabled = true;
    std::size_t _interactiveMin = 1024;
    std::size_t _interactiveMax = 4096;
    std::size_t _fixedBudget = 0;

    std::size_t _schedBudget = 4096;
    std::size_t _interactiveBudget = 1024;
    int _cooldown = 0;
    int _burstFrames = 0;

    std::array<double, 8> _history{};
    std::size_t _historyCount = 0;
    std::size_t _historyPos = 0;
    std::uint64_t _lastSampleCount = 0;
    std::uint64_t _totalSamples = 0;
    double _lastSampleMs = 0.0;
    double _controllerMs = 0.0;
    // Shrink-side statistic: p90 over the newest four samples. The median
    // above drives growth and telemetry; shrinking reacts to the short
    // window so a cost spike sheds budget within a few samples instead of
    // waiting for it to dominate eight.
    double _shrinkMs = 0.0;
};

} // namespace viewer
