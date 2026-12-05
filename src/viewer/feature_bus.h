#pragma once

// Decoupling bus between the viewer frame loop and optional optimizations.
//
// Producers (the frame loop, input handling, GPU query polling) only emit.
// Consumers (budget controller, telemetry, pipeline/scheduler config) only
// subscribe at startup through RAII fvm::Connection handles. No module holds
// a pointer to another module; the bus is the only shared object.

#include "features.h"
#include "signals.h"

#include <cstdint>

namespace viewer {

struct FrameEvent
{
    const float* viewProj = nullptr;
    const float* frustum = nullptr;
    const float* eye = nullptr;
    int width = 0;
    int height = 0;
    double motionT = 0.0;
    const char* phase = "static";
    std::uint64_t frameIndex = 0;
    bool interacting = false;
};

struct GpuSampleEvent
{
    double gpuMs = 0.0;      // draw + cull, most recent completed query
    std::uint64_t sampleCount = 0; // gpuDrawSamples, dedup key
};

struct BenchmarkEndEvent
{
    double elapsedMs = 0.0;
    double fps = 0.0;
};

struct FeatureBus
{
    // Configuration snapshots. Emitted once at startup and once per model
    // load, so subsystems reconfigure themselves instead of being poked by
    // the frame loop on every iteration.
    fvm::Signal<const FeatureConfig&> configChanged;

    // Frame-boundary hooks. frameRendered fires after the scene draw and
    // before the buffer swap, where Hi-Z/telemetry must run.
    fvm::Signal<const FrameEvent&> frameRendered;

    // Interaction and teleport notifications from input/camera code.
    fvm::Signal<> inputActivity;
    fvm::Signal<> cameraJump;

    // GPU timer results, published once per new query sample.
    fvm::Signal<const GpuSampleEvent&> gpuSample;

    // Benchmark summary, published after the timing window closes.
    fvm::Signal<const BenchmarkEndEvent&> benchmarkEnd;
};

} // namespace viewer
