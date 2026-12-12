#include "telemetry.h"

#include <algorithm>
#include <cstdio>

namespace viewer {

void ScheduleTelemetry::log(const FrameEvent& frame,
                            const BudgetController& controller,
                            const ScheduleSnapshot& snapshot)
{
    const std::size_t eff = frame.interacting
        ? std::min<std::size_t>(controller.rawBudget(), controller.interactiveBudget())
        : controller.rawBudget();
    const std::size_t actual = controller.budgetFor(frame.interacting);

    std::printf("[sched] t=%.2f phase=%s active=%zu visible=%llu total=%zu "
                "budget=%zu eff=%zu burst=%d draw=%.2f evict=%zu evtotal=%zu atiles=%zu "
                "interacting=%d actual=%zu gpu=%.2f ctrl=%.2f io=%u rs=%u "
                "cap=%zu acost=%zu\n",
                frame.motionT, frame.phase,
                snapshot.active,
                static_cast<unsigned long long>(snapshot.visible),
                snapshot.total,
                controller.rawBudget(), eff, controller.burstFrames(),
                snapshot.avgGpuDrawMs,
                snapshot.evictedLast, snapshot.evictedTotal, snapshot.activeTiles,
                frame.interacting ? 1 : 0,
                actual, controller.lastSampleMs(), controller.controllerMs(),
                controller.ioLoadBudgetFor(frame.interacting),
                snapshot.resortMinFrames,
                snapshot.costCap, snapshot.activeCost);
    std::fprintf(stderr, " center=%.3f cov=%.3f sel=%zu/%zu movingCulled=%zu",
                 snapshot.centerCoverage, snapshot.coverageActive,
                 snapshot.selectedActive, snapshot.selectedTotal,
                 snapshot.movingCulled);
    std::fprintf(stderr, " prefetchHits=%zu", snapshot.prefetchHits);
}

void reportHiz(std::uint32_t usedFrames, std::uint32_t skippedFrames,
               std::uint32_t buildFrames, std::uint32_t reusedFrames)
{
    std::printf("[hiz] frames used=%u skipped(camera moved)=%u | "
                "build=%u reused(static)=%u\n",
                usedFrames, skippedFrames, buildFrames, reusedFrames);
}

void reportLod(float lodPx, std::uint64_t candidates, std::uint64_t submitted)
{
    std::printf("[lod] px<%.1f candidates=%llu (%.1f%% of submitted)\n",
                lodPx, static_cast<unsigned long long>(candidates),
                submitted ? 100.0 * static_cast<double>(candidates) /
                            static_cast<double>(submitted) : 0.0);
}

} // namespace viewer
