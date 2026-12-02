// Bridges ufbx's internal task scheduler to a plain std::thread worker pool.
//
// ufbx can hand out batches of independent tasks - most importantly the
// parsing of large ASCII arrays and inflate blocks - and expects the host to
// execute them and report completion per group. Without a pool, ufbx falls
// back to single threaded parsing, which dominates the conversion time of
// large ASCII FBX files.
//
// The adapter keeps one counter per ufbx group: ufbx waits for a group before
// it reuses it, so at most one batch per group is ever outstanding.
#pragma once

#include <ufbx.h>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

namespace fvm {

class UfbxThreadPool
{
public:
    explicit UfbxThreadPool(unsigned threadCount);
    ~UfbxThreadPool();

    UfbxThreadPool(const UfbxThreadPool&) = delete;
    UfbxThreadPool& operator=(const UfbxThreadPool&) = delete;

    // Fill `out` so that ufbx dispatches its work to this pool.
    void attach(ufbx_thread_pool* out);

    unsigned workerCount() const { return static_cast<unsigned>(_workers.size()); }

private:
    struct Task
    {
        ufbx_thread_pool_context ctx = 0;
        uint32_t index = 0;
        uint32_t group = 0;
    };

    void workerLoop();

    static bool initFn(void* user, ufbx_thread_pool_context ctx, const ufbx_thread_pool_info* info);
    static void runFn(void* user, ufbx_thread_pool_context ctx, uint32_t group, uint32_t startIndex, uint32_t count);
    static void waitFn(void* user, ufbx_thread_pool_context ctx, uint32_t group, uint32_t maxIndex);
    static void freeFn(void* user, ufbx_thread_pool_context ctx);

    std::vector<std::thread> _workers;
    std::deque<Task> _queue;
    std::mutex _mutex;
    std::condition_variable _workAvailable;
    std::condition_variable _groupIdle;
    // Number of tasks dispatched but not yet finished, per ufbx group.
    uint32_t _pending[UFBX_THREAD_GROUP_COUNT] = {};
    bool _stop = false;
};

} // namespace fvm
