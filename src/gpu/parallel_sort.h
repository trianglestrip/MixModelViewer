// Parallel sort for the scheduler's and the residency manager's priority
// orders. Both comparators are total orders (keys, then id), so the sorted
// sequence is identical to std::sort's - only the wall time changes.
#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>

#include "taskflow/taskflow.hpp"
#include "taskflow/algorithm/sort.hpp"

namespace gpu {

// Shared across translation units in the process: the executor owns the
// worker threads, so it must not be created per sort.
inline tf::Executor& parallelSortExecutor()
{
    static tf::Executor executor;
    return executor;
}

// std::sort below `minCount` (Taskflow setup costs more than it saves),
// Taskflow's parallel pdqsort above it.
template <typename It, typename Cmp>
inline void parallelSort(It begin, It end, Cmp cmp, std::size_t minCount)
{
    if (static_cast<std::size_t>(std::distance(begin, end)) < minCount)
    {
        std::sort(begin, end, cmp);
        return;
    }
    tf::Taskflow flow;
    flow.sort(begin, end, cmp);
    parallelSortExecutor().run(flow).wait();
}

} // namespace gpu
