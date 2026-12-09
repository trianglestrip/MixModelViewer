// Lightweight CPU profiling / instrumentation (header-only).
//
// Two intended use sites:
//   - the fvm_viewer frame loop: FVM_SCOPED_TIMER zones around per-frame
//     stages, with beginFrame()/endFrame() collecting a per-zone snapshot
//     that can be dumped as CSV for pandas / benchmark analysis;
//   - the fbx2fvm converter: stage zones timed across Taskflow worker
//     threads, with aggregate stats dumped once at the end.
//
// Zone names must be string literals (static storage duration): the registry
// is keyed by pointer identity so the per-sample hot path never allocates.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace fvm {
namespace profile {

// Aggregated statistics for one named zone.
struct Stats
{
    uint64_t count = 0;
    double totalMs = 0.0;
    double minMs = 0.0;
    double maxMs = 0.0;
};

namespace detail
{
    // Registry entry. `key` is the string-literal pointer the call site
    // passed; lookup compares pointers, so samples never allocate. Entries
    // live for the whole process (dozens of zones at most).
    struct ZoneEntry
    {
        const char* key = nullptr;
        std::string name;
        Stats stats;
    };

    // One global instance per process (inline variables keep the header
    // header-only without per-TU copies).
    inline std::mutex g_mutex;
    inline std::vector<ZoneEntry> g_zones;
    inline std::vector<std::pair<const char*, double>> g_frameZones;
    inline bool g_frameOpen = false;
    inline bool g_frameLogEnabled = false;
    inline uint64_t g_frameId = 0;
    inline std::vector<std::vector<std::pair<const char*, double>>> g_frames;
    inline std::vector<const char*> g_zoneOrder;
    inline std::vector<std::pair<const char*, double>> g_lastFrame;

    // Caller must hold g_mutex. Linear search is fine - zone count is tiny.
    // inline: the header is included by several translation units of one exe.
    inline ZoneEntry* findOrRegister(const char* key)
    {
        for (ZoneEntry& e : g_zones)
        {
            if (e.key == key)
                return &e;
        }
        g_zones.push_back(ZoneEntry{key, std::string(key), Stats{}});
        return &g_zones.back();
    }

    // Caller must hold g_mutex.
    inline const char* zoneDisplayName(const char* key)
    {
        for (const ZoneEntry& e : g_zones)
        {
            if (e.key == key)
                return e.name.c_str();
        }
        return key;
    }
} // namespace detail

// RAII CPU timer. The constructor records the start; the destructor adds the
// elapsed milliseconds to the aggregate registry AND to the current frame
// zone (if a frame is open). Safe to use on worker threads.
class ScopedTimer
{
public:
    explicit ScopedTimer(const char* name)
        : _name(name)
        , _start(std::chrono::steady_clock::now())
    {
    }

    ~ScopedTimer()
    {
        const auto end = std::chrono::steady_clock::now();
        // Floating-point duration avoids truncation to clock ticks.
        const double ms = std::chrono::duration<double, std::milli>(end - _start).count();

        std::lock_guard<std::mutex> lock(detail::g_mutex);
        detail::ZoneEntry* entry = detail::findOrRegister(_name);
        Stats& s = entry->stats;
        if (s.count == 0)
        {
            s.minMs = ms;
            s.maxMs = ms;
        }
        else
        {
            s.minMs = std::min(s.minMs, ms);
            s.maxMs = std::max(s.maxMs, ms);
        }
        s.count += 1;
        s.totalMs += ms;

        // Converter worker threads may hold timers while a frame is open;
        // the brief mutex contention is an accepted cost.
        if (detail::g_frameOpen)
            detail::g_frameZones.emplace_back(_name, ms);
    }

    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;

private:
    const char* _name;
    std::chrono::steady_clock::time_point _start;
};

// Aggregate registry dump, sorted by totalMs descending. One row per zone:
// name, count, total ms, avg ms, min ms, max ms. `label` is printed as a
// header line (e.g. "[profile] fbx2fvm").
inline void dumpToStdout(const char* label)
{
    std::vector<detail::ZoneEntry> entries;
    {
        std::lock_guard<std::mutex> lock(detail::g_mutex);
        entries = detail::g_zones;
    }
    std::sort(entries.begin(), entries.end(),
        [](const detail::ZoneEntry& a, const detail::ZoneEntry& b)
        {
            return a.stats.totalMs > b.stats.totalMs;
        });

    // Share of the summed zone time. Zones are not necessarily disjoint
    // (nested or overlapping scopes double count), so this is a budget
    // overview, not an exact frame decomposition.
    double sumTotal = 0.0;
    for (const detail::ZoneEntry& e : entries) sumTotal += e.stats.totalMs;

    std::printf("[profile] %s\n", label);
    std::printf("%-32s %10s %12s %10s %10s %10s %8s\n",
        "zone", "count", "total ms", "avg ms", "min ms", "max ms", "share%");
    for (const detail::ZoneEntry& e : entries)
    {
        const Stats& s = e.stats;
        const double avg = s.count > 0 ? s.totalMs / static_cast<double>(s.count) : 0.0;
        const double share = sumTotal > 0.0 ? 100.0 * s.totalMs / sumTotal : 0.0;
        std::printf("%-32s %10llu %12.4f %10.4f %10.4f %10.4f %7.1f%%\n",
            e.name.c_str(),
            static_cast<unsigned long long>(s.count),
            s.totalMs, avg, s.minMs, s.maxMs, share);
    }
}

// Frame-scoped recording. beginFrame()/endFrame() are MAIN-THREAD ONLY.
// beginFrame() clears the current-frame zone accumulation; endFrame()
// snapshots the frame (frame id = auto-increment, starts at 1) into the
// in-memory frame log when frame logging is enabled.
inline void beginFrame()
{
    std::lock_guard<std::mutex> lock(detail::g_mutex);
    detail::g_frameZones.clear();
    detail::g_frameOpen = true;
}

inline void endFrame()
{
    std::lock_guard<std::mutex> lock(detail::g_mutex);
    detail::g_frameOpen = false;

    // The HUD snapshot is always refreshed so live timings work even with
    // the frame log disabled.
    detail::g_lastFrame = detail::g_frameZones;

    if (detail::g_frameLogEnabled)
    {
        detail::g_frameId += 1;
        detail::g_frames.push_back(detail::g_frameZones);

        // Union of zones in first-seen order defines the CSV column layout.
        for (const std::pair<const char*, double>& z : detail::g_frameZones)
        {
            const char* key = z.first;
            if (std::find(detail::g_zoneOrder.begin(), detail::g_zoneOrder.end(), key)
                == detail::g_zoneOrder.end())
            {
                detail::g_zoneOrder.push_back(key);
            }
        }
    }
}

// Enable/disable frame collection (default off). When enabled, endFrame()
// keeps a per-zone snapshot per frame in memory (bounded by frame count,
// not time - fine for benchmark runs of minutes).
inline void enableFrameLog(bool on)
{
    std::lock_guard<std::mutex> lock(detail::g_mutex);
    detail::g_frameLogEnabled = on;
}

// Write the collected frames as CSV: header "frame,<zone1>,<zone2>,..." with
// zones in first-seen order (union over all frames); missing zones in a row
// are written as 0. Returns false + prints to stderr when the file cannot be
// opened. Safe to call when zero frames were collected (writes header only).
inline bool writeFrameLogCsv(const char* csvPath)
{
    std::vector<std::vector<std::pair<const char*, double>>> frames;
    std::vector<const char*> zoneOrder;
    {
        std::lock_guard<std::mutex> lock(detail::g_mutex);
        frames = detail::g_frames;
        zoneOrder = detail::g_zoneOrder;
    }

    std::ofstream out(csvPath);
    if (!out.is_open())
    {
        std::fprintf(stderr, "[profile] failed to open CSV file: %s\n", csvPath);
        return false;
    }

    out << "frame";
    for (const char* key : zoneOrder)
        out << ',' << detail::zoneDisplayName(key);
    out << '\n';

    // No per-frame timestamps: the frame index is enough for analysis.
    out << std::fixed << std::setprecision(4);
    for (size_t f = 0; f < frames.size(); ++f)
    {
        out << (f + 1);
        for (const char* key : zoneOrder)
        {
            double ms = 0.0;
            for (const std::pair<const char*, double>& z : frames[f])
            {
                if (z.first == key)
                {
                    ms = z.second;
                    break;
                }
            }
            out << ',' << ms;
        }
        out << '\n';
    }
    return true;
}

// Snapshot of the most recently ENDed frame (zones -> milliseconds, in
// first-seen order). Empty when no frame has ended. The viewer's HUD reads
// this to display live per-zone timings.
inline std::vector<std::pair<const char*, double>> lastFrameZones()
{
    std::lock_guard<std::mutex> lock(detail::g_mutex);
    return detail::g_lastFrame;
}

} // namespace profile
} // namespace fvm

#define FVM_SCOPED_TIMER_CONCAT2(a, b) a##b
#define FVM_SCOPED_TIMER_CONCAT(a, b) FVM_SCOPED_TIMER_CONCAT2(a, b)

#define FVM_SCOPED_TIMER(name) \
    ::fvm::profile::ScopedTimer FVM_SCOPED_TIMER_CONCAT(fvmScopedTimer_, __LINE__)(name)
