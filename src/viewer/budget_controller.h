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
        std::size_t minBudget = 256;       // --target-fps branch
        std::size_t maxBudget = 500000;    // --target-fps branch
        std::size_t streamingCap = 8192;   // GPU-time branch
        std::size_t budgetFloor = 1024;    // GPU-time branch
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

    // Model reload restarts the trajectory but keeps the chosen switches.
    void reset();

    // Signal slots.
    void onGpuSample(const GpuSampleEvent& sample);
    void onCameraJump();

    // Called once per frame after polling. Returns nothing: the caller reads
    // budgetFor(interacting) so telemetry reports the exact value applied.
    void update(bool interacting, bool complete, double frameMs);

    // Effective scheduler budget, including interaction clamp and burst ramp.
    std::size_t budgetFor(bool interacting) const;

    // Telemetry accessors.
    std::size_t rawBudget() const { return _schedBudget; }
    std::size_t interactiveBudget() const { return _interactiveBudget; }
    double controllerMs() const { return _controllerMs; }
    double lastSampleMs() const { return _lastSampleMs; }
    int burstFrames() const { return _burstFrames; }
    bool adaptiveEnabled() const { return _adaptive; }
    bool targetFpsEnabled() const { return _targetFpsMode; }
    double targetFps() const { return _targetFps; }

private:
    void refreshMedian();
    void refreshInteractiveBudget();

    Config _cfg;
    bool _adaptive = true;
    bool _jumpBurst = true;
    bool _targetFpsMode = false;
    double _targetFps = 0.0;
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
};

} // namespace viewer
