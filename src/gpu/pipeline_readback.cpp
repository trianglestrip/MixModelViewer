#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"
#include "profile.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include "pipeline_internal.h"

namespace gpu {

uint64_t Pipeline::readVisibleCount(osg::GLExtensions* g)
{
    if (!_initialized || _buffers.geometryCount == 0) return 0;
    // The most recently written slot holds the newest counts.
    const int slot = (_ringSlot + UploadedBuffers::kFrameRingSlots - 1) % UploadedBuffers::kFrameRingSlots;
    std::vector<uint32_t> counts(_buffers.geometryCount, 0);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.countSsbo[slot]);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          counts.size() * sizeof(uint32_t), counts.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    uint64_t total = 0;
    for (uint32_t c : counts) total += c;
    // Keep the per-geometry view in sync: benchmark summaries print it right
    // after this blocking read, and lastVisibleCounts() must not go stale.
    _ringCounts = std::move(counts);
    _visibleCountsValid = true;
    return total;
}

uint64_t Pipeline::readRescueCount(osg::GLExtensions* g)
{
    if (!_initialized || _buffers.geometryCount == 0) return 0;
    const int slot = (_ringSlot + UploadedBuffers::kFrameRingSlots - 1) % UploadedBuffers::kFrameRingSlots;
    std::vector<uint32_t> counts(_buffers.geometryCount * 2, 0);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.countSsbo[slot]);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          counts.size() * sizeof(uint32_t), counts.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // Rescue counts are seeded with the pass-1 counts, so the appended
    // (rescued) instances are the difference of the two segments.
    uint64_t total = 0;
    for (size_t gi = 0; gi < _buffers.geometryCount; ++gi)
    {
        const uint32_t pass1 = counts[gi];
        const uint32_t rescue = counts[_buffers.rescueCountIndex() + gi];
        if (rescue > pass1) total += rescue - pass1;
    }
    return total;
}

uint32_t Pipeline::readRescueCandidateCount(osg::GLExtensions* g)
{
    if (!_initialized || _retestListSsbo == 0) return 0;
    uint32_t count = 0;
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _retestListSsbo);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(uint32_t), &count);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    return count;
}

bool Pipeline::pollVisibleCount(osg::GLExtensions* g, uint64_t* out)
{
    if (!_initialized || _buffers.geometryCount == 0) return false;
    if (!g->glClientWaitSync) return false;

    // Walk the ring from the oldest slot forward and take the first one
    // whose fence has already signalled. That count belongs to a frame that
    // has completed, so reading it cannot stall the pipeline.
    for (int step = 0; step < UploadedBuffers::kFrameRingSlots; ++step)
    {
        const int slot = (_ringSlot + UploadedBuffers::kFrameRingSlots - 1 - step)
                       % UploadedBuffers::kFrameRingSlots;
        osg::GLsync fence = _ringFence[slot];
        if (!fence) continue;

        const GLenum status = g->glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) continue;

        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.countSsbo[slot]);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                              _ringCounts.size() * sizeof(uint32_t), _ringCounts.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        uint64_t total = 0;
        for (uint32_t c : _ringCounts) total += c;
        _visibleCountsValid = true;
        if (out) *out = total;

        // Interaction LOD proxy: the extra command's instanceCount of the
        // SAME completed frame (the fence above already guaranteed the cull
        // finished, so this read cannot stall). Tracks the last value and
        // the run peak for the benchmark summary.
        if (_buffers.cubeVao != 0 && _buffers.geometryCount > 0)
        {
            const GLintptr proxyOffset = static_cast<GLintptr>(
                _buffers.proxyCommandIndex() * sizeof(DrawElementsIndirectCommand) +
                offsetof(DrawElementsIndirectCommand, instanceCount));
            uint32_t proxyCount = 0;
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[slot]);
            g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, proxyOffset,
                                  sizeof(uint32_t), &proxyCount);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            _stats.lastProxyCount = proxyCount;
            _stats.proxyCountMax = std::max(_stats.proxyCountMax,
                                            _stats.lastProxyCount);
        }

        g->glDeleteSync(fence);
        _ringFence[slot] = nullptr;
        return true;
    }
    return false;
}

bool Pipeline::pollTileVisibleMask(osg::GLExtensions* g, std::vector<uint8_t>* out)
{
    if (!_initialized || !_tileMaskValid || _buffers.tileCount == 0 || !out)
        return false;
    if (!g->glClientWaitSync || !g->glGetBufferSubData) return false;

    // Walk the ring oldest-first: _tileMaskSlot points at the NEXT slot to
    // be written, which holds the oldest live snapshot, so consuming in
    // +1 steps takes the frames in submission order (a newest-first walk
    // could hand back a mask older than the one consumed the frame before).
    // The first signalled, unconsumed slot wins; fences signal in order, so
    // missing a frame here only means the mask is a few frames staler -
    // acceptable for an ordering hint.
    for (int step = 0; step < UploadedBuffers::kFrameRingSlots; ++step)
    {
        const int slot = (_tileMaskSlot + step) % UploadedBuffers::kFrameRingSlots;
        osg::GLsync fence = _tileMaskFence[slot];
        if (!fence || _tileMaskConsumed[slot]) continue;

        const GLenum status = g->glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
        if (status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED) continue;

        // uint32 flags -> 0/1 bytes for the scheduler.
        if (_tileMaskStaging.size() != _buffers.tileCount)
            _tileMaskStaging.assign(_buffers.tileCount, 0);
        g->glBindBuffer(GL_COPY_WRITE_BUFFER, _tileMaskReadSsbo[slot]);
        g->glGetBufferSubData(GL_COPY_WRITE_BUFFER, 0,
                              static_cast<GLsizeiptr>(_buffers.tileCount * sizeof(uint32_t)),
                              _tileMaskStaging.data());
        g->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        out->resize(_buffers.tileCount);
        for (size_t t = 0; t < _buffers.tileCount; ++t)
            (*out)[t] = _tileMaskStaging[t] ? 1 : 0;
        _lastTileVisibleMask = *out;

        g->glDeleteSync(fence);
        _tileMaskFence[slot] = nullptr;
        _tileMaskConsumed[slot] = true;
        return true;
    }
    return false;
}

uint64_t Pipeline::readLodCount(osg::GLExtensions* g)
{
    if (!_initialized || _buffers.geometryCount == 0) return 0;
    std::vector<uint32_t> counts(_buffers.geometryCount, 0);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.lodCountSsbo);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          static_cast<GLsizeiptr>(counts.size() * sizeof(uint32_t)),
                          counts.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    uint64_t total = 0;
    for (uint32_t c : counts) total += c;
    return total;
}

bool Pipeline::pollGpuCullMs(osg::GLExtensions* g)
{
    if (!_timerActive) return false;

    // Walk the ring and take the first result the GPU has already finished.
    // Results arrive in submission order, but probing all slots is cheap and
    // tolerant of a query that is still open.
    for (int i = 0; i < kTimerSlots; ++i)
    {
        if (_cullQueryConsumed[i]) continue;
        GLuint available = GL_FALSE;
        g->glGetQueryObjectuiv(_timerQuery[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;

        GLuint64 ns = 0;
        g->glGetQueryObjectui64v(_timerQuery[i], GL_QUERY_RESULT, &ns);
        _cullQueryConsumed[i] = true;
        _stats.lastGpuCullMs = static_cast<double>(ns) / 1.0e6;
        _stats.gpuCullMsSum += _stats.lastGpuCullMs;
        ++_stats.gpuCullSamples;
        return true;
    }
    return false;
}

bool Pipeline::pollGpuDrawMs(osg::GLExtensions* g)
{
    if (!_timerActive) return false;
    for (int i = 0; i < kTimerSlots; ++i)
    {
        if (_drawQueryConsumed[i]) continue;
        GLuint available = GL_FALSE;
        g->glGetQueryObjectuiv(_drawQuery[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;

        GLuint64 ns = 0;
        g->glGetQueryObjectui64v(_drawQuery[i], GL_QUERY_RESULT, &ns);
        _drawQueryConsumed[i] = true;
        _stats.lastGpuDrawMs = static_cast<double>(ns) / 1.0e6;
        _stats.gpuDrawMsSum += _stats.lastGpuDrawMs;
        ++_stats.gpuDrawSamples;
        return true;
    }
    return false;
}

bool Pipeline::pollInstanceCullMs(osg::GLExtensions* g)
{
    if (!_timerActive) return false;
    for (int i = 0; i < kTimerSlots; ++i)
    {
        GLuint availA = GL_FALSE, availB = GL_FALSE;
        g->glGetQueryObjectuiv(_tsA[i], GL_QUERY_RESULT_AVAILABLE, &availA);
        g->glGetQueryObjectuiv(_tsB[i], GL_QUERY_RESULT_AVAILABLE, &availB);
        if (!availA || !availB) continue;

        GLuint64 nsA = 0, nsB = 0;
        g->glGetQueryObjectui64v(_tsA[i], GL_QUERY_RESULT, &nsA);
        g->glGetQueryObjectui64v(_tsB[i], GL_QUERY_RESULT, &nsB);
        if (nsB >= nsA)
        {
            _stats.gpuInstanceCullMsSum += static_cast<double>(nsB - nsA) / 1.0e6;
            ++_stats.gpuInstanceCullSamples;
        }
        return true;
    }
    return false;
}

bool Pipeline::validateVisibleCounts(osg::GLExtensions* g, std::string* error,
                                      uint64_t* visibleTotal, uint64_t* submittedTotal)
{
    if (!_initialized || _buffers.geometryCount == 0)
    {
        if (visibleTotal) *visibleTotal = 0;
        return true;
    }
    const int slot = (_ringSlot + UploadedBuffers::kFrameRingSlots - 1)
                    % UploadedBuffers::kFrameRingSlots;

    std::vector<uint32_t> counts(_buffers.geometryCount, 0);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.countSsbo[slot]);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          counts.size() * sizeof(uint32_t), counts.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    std::vector<DrawElementsIndirectCommand> commands(_buffers.geometryCount);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[slot]);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          commands.size() * sizeof(DrawElementsIndirectCommand),
                          commands.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    uint64_t total = 0;
    uint64_t submitted = 0;
    for (size_t gi = 0; gi < counts.size(); ++gi)
    {
        const uint32_t count = counts[gi];
        total += count;
        submitted += commands[gi].instanceCount;

        if (commands[gi].instanceCount != count)
        {
            if (error)
                *error = "geometry " + std::to_string(gi) + ": visible count " +
                         std::to_string(count) + " but command.instanceCount " +
                         std::to_string(commands[gi].instanceCount) +
                         " (the per-frame reset did not clear the previous count)";
            return false;
        }

        const uint32_t capacity = gi < _buffers.geometryCapacity.size()
                                ? _buffers.geometryCapacity[gi] : 0u;
        if (count > capacity)
        {
            if (error)
                *error = "geometry " + std::to_string(gi) + ": visible count " +
                         std::to_string(count) + " exceeds the compact-list capacity " +
                         std::to_string(capacity);
            return false;
        }
    }
    if (visibleTotal) *visibleTotal = total;
    if (submittedTotal) *submittedTotal = submitted;
    return true;
}

} // namespace gpu
