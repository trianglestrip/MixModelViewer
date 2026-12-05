#pragma once

// Decoupling bus between the viewer frame loop and optional optimizations.
//
// Producers (the frame loop, GPU query polling) only emit. Consumers
// (budget controller, pipeline/scheduler config) only subscribe at startup
// through RAII fvm::Connection handles. No module holds a pointer to another
// module; the bus is the only shared object.

#include "features.h"
#include "signals.h"

#include <cstdint>

namespace viewer {

// Fields the telemetry/log path actually reads. The matrix/viewport/eye
// copies used to ride along for a frameRendered signal that had no
// subscribers.
struct FrameEvent
{
    double motionT = 0.0;
    const char* phase = "static";
    bool interacting = false;
};

struct GpuSampleEvent
{
    double gpuMs = 0.0;      // draw + cull, most recent completed query
    std::uint64_t sampleCount = 0; // gpuDrawSamples, dedup key
};

struct FeatureBus
{
    // Configuration snapshots. Emitted once at startup and once per model
    // load, so subsystems reconfigure themselves instead of being poked by
    // the frame loop on every iteration.
    fvm::Signal<const FeatureConfig&> configChanged;

    // Camera teleport notification (budget burst).
    fvm::Signal<> cameraJump;

    // GPU timer results, published once per new query sample.
    fvm::Signal<const GpuSampleEvent&> gpuSample;
};

} // namespace viewer
