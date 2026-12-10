// Frame-interval percentiles shared by fvm_viewer's exit summary and
// fbx_viewer's benchmark output. Both used to carry their own copy of the
// sort/mean/stddev block.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

namespace viewer {

struct FrameTimeSummary
{
    std::size_t frames = 0;
    double meanMs = 0.0;
    double fps = 0.0;
    double p50Ms = 0.0;
    double p95Ms = 0.0;
    double p99Ms = 0.0;
    double stddevMs = 0.0;
};

// Intervals are taken from consecutive timestamps, so the first sample is
// not counted as a frame interval (same contract as the old inline code).
inline FrameTimeSummary summarizeFrameTimes(const std::vector<double>& frameTimes)
{
    FrameTimeSummary out;
    out.frames = frameTimes.size();
    if (frameTimes.size() < 3) return out;

    std::vector<double> intervals;
    intervals.reserve(frameTimes.size() - 1);
    for (size_t i = 1; i < frameTimes.size(); ++i)
        intervals.push_back(frameTimes[i] - frameTimes[i - 1]);
    std::sort(intervals.begin(), intervals.end());

    double sum = 0.0;
    for (double v : intervals) sum += v;
    const double mean = sum / static_cast<double>(intervals.size());
    double var = 0.0;
    for (double v : intervals) var += (v - mean) * (v - mean);

    out.meanMs = mean;
    out.fps = mean > 0.0 ? 1000.0 / mean : 0.0;
    out.p50Ms = intervals[intervals.size() / 2];
    out.p95Ms = intervals[static_cast<size_t>(intervals.size() * 0.95)];
    out.p99Ms = intervals[static_cast<size_t>(intervals.size() * 0.99)];
    out.stddevMs = std::sqrt(var / static_cast<double>(intervals.size()));
    return out;
}

} // namespace viewer
