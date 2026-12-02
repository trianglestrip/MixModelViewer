#include "ufbx_thread_pool.h"

#include <algorithm>

namespace fvm {

UfbxThreadPool::UfbxThreadPool(unsigned threadCount)
{
    if (threadCount == 0) return;
    _workers.reserve(threadCount);
    for (unsigned i = 0; i < threadCount; ++i)
        _workers.emplace_back([this] { workerLoop(); });
}

UfbxThreadPool::~UfbxThreadPool()
{
    {
        std::lock_guard<std::mutex> lock(_mutex);
        _stop = true;
    }
    _workAvailable.notify_all();
    for (std::thread& worker : _workers)
    {
        if (worker.joinable()) worker.join();
    }
}

void UfbxThreadPool::attach(ufbx_thread_pool* out)
{
    if (!out) return;
    out->user = this;
    out->init_fn = &UfbxThreadPool::initFn;
    out->run_fn = &UfbxThreadPool::runFn;
    out->wait_fn = &UfbxThreadPool::waitFn;
    out->free_fn = &UfbxThreadPool::freeFn;
}

bool UfbxThreadPool::initFn(void* user, ufbx_thread_pool_context ctx, const ufbx_thread_pool_info* info)
{
    (void)user;
    (void)ctx;
    (void)info;
    return true;
}

void UfbxThreadPool::runFn(void* user, ufbx_thread_pool_context ctx, uint32_t group,
                            uint32_t startIndex, uint32_t count)
{
    auto* self = static_cast<UfbxThreadPool*>(user);
    if (!self || count == 0) return;

    {
        std::lock_guard<std::mutex> lock(self->_mutex);
        self->_pending[group % UFBX_THREAD_GROUP_COUNT] += count;
        for (uint32_t i = 0; i < count; ++i)
            self->_queue.push_back(Task{ctx, startIndex + i, group % UFBX_THREAD_GROUP_COUNT});
    }
    self->_workAvailable.notify_all();
}

void UfbxThreadPool::waitFn(void* user, ufbx_thread_pool_context ctx, uint32_t group, uint32_t maxIndex)
{
    (void)ctx;
    (void)maxIndex;
    auto* self = static_cast<UfbxThreadPool*>(user);
    if (!self) return;

    std::unique_lock<std::mutex> lock(self->_mutex);
    const uint32_t slot = group % UFBX_THREAD_GROUP_COUNT;
    self->_groupIdle.wait(lock, [self, slot] { return self->_pending[slot] == 0; });
}

void UfbxThreadPool::freeFn(void* user, ufbx_thread_pool_context ctx)
{
    (void)ctx;
    auto* self = static_cast<UfbxThreadPool*>(user);
    if (!self) return;
    // ufbx has waited for every group by the time this runs, so the workers
    // can be retired here instead of in the destructor.
    {
        std::lock_guard<std::mutex> lock(self->_mutex);
        self->_stop = true;
    }
    self->_workAvailable.notify_all();
    for (std::thread& worker : self->_workers)
    {
        if (worker.joinable()) worker.join();
    }
    self->_workers.clear();
}

void UfbxThreadPool::workerLoop()
{
    for (;;)
    {
        Task task;
        {
            std::unique_lock<std::mutex> lock(_mutex);
            _workAvailable.wait(lock, [this] { return _stop || !_queue.empty(); });
            if (_queue.empty())
            {
                if (_stop) return;
                continue;
            }
            task = _queue.front();
            _queue.pop_front();
        }

        ufbx_thread_pool_run_task(task.ctx, task.index);

        {
            std::lock_guard<std::mutex> lock(_mutex);
            --_pending[task.group];
            if (_pending[task.group] == 0) _groupIdle.notify_all();
        }
    }
}

} // namespace fvm
