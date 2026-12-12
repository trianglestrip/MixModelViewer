#pragma once

// Verification/telemetry output, detached from the frame loop.
//
// The viewer collects plain numbers into a snapshot and hands it to these
// functions; they never reach back into Pipeline, Scheduler or the controller.
// Every report is gated by a Feature switch at the call site.

#include "budget_controller.h"
#include "feature_bus.h"

#include <cstddef>
#include <cstdint>

namespace viewer {

struct ScheduleSnapshot
{
    std::size_t active = 0;
    std::uint64_t visible = 0;
    std::size_t total = 0;
    std::size_t evictedLast = 0;
    std::size_t evictedTotal = 0;
    std::size_t activeTiles = 0;
    // Sustained cost cap state (cost-weighted units) for the cap trajectory.
    std::size_t costCap = 0;
    std::size_t activeCost = 0;
    float centerCoverage = 0.0f;
    float coverageActive = 0.0f;
    std::size_t selectedActive = 0;
    std::size_t movingCulled = 0;
    std::size_t prefetchHits = 0;
    std::size_t selectedTotal = 0;
    double avgGpuDrawMs = 0.0;
    // Current minimum updates between scheduler re-sorts (build budget).
    std::uint32_t resortMinFrames = 0;
};

class ScheduleTelemetry
{
public:
    // One line every 15 frames; identical field order to the previous
    // in-main.cpp printf so tools/analyze_sched_log.py keeps working.
    void log(const FrameEvent& frame, const BudgetController& controller,
             const ScheduleSnapshot& snapshot);
};

void reportHiz(std::uint32_t usedFrames, std::uint32_t skippedFrames,
               std::uint32_t buildFrames, std::uint32_t reusedFrames);
void reportLod(float lodPx, std::uint64_t candidates, std::uint64_t submitted);

} // namespace viewer
