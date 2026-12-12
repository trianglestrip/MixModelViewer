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
        // Bit 0 = visible, bits 8..15 = visible proxy boxes (0..8):
        // pixel-coverage estimate for the scheduling priority.
        _lastTileCoverage.resize(_buffers.tileCount);
        for (size_t t = 0; t < _buffers.tileCount; ++t)
        {
            const uint32_t word = _tileMaskStaging[t];
            (*out)[t] = (word & 1u) ? 1 : 0;
            _lastTileCoverage[t] = static_cast<uint8_t>((word >> 8) & 0xffu);
        }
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

    // The full array is 3G+1 entries: G triangles, G edges, one proxy, G
    // rescue triangles. Older notes said 3G+2; the rescue segment ends at
    // index 3G inclusive, so 3G+1 is the exact count. Reading commandCount()
    // bytes therefore never overruns the allocation (an off-by-one here made
    // glGetBufferSubData fail with GL_INVALID_OPERATION and zeroed the read).
    std::vector<DrawElementsIndirectCommand> commands(_buffers.commandCount());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[slot]);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          commands.size() * sizeof(DrawElementsIndirectCommand),
                          commands.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    const bool edgesExpected = _edgesEnabled && _buffers.hasEdges;
    const size_t edgeBase = _buffers.geometryCount;
    const size_t proxyBase = _buffers.proxyCommandIndex();
    const size_t rescueBase = _buffers.rescueTriangleCommandIndex();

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

        // Edge segment: the cull pass mirrors the visible count into the
        // second half only while the edge draw will run. When the feature is
        // off (or the file has no edges) the reset must leave it at zero.
        const uint32_t edgeCount = commands[edgeBase + gi].instanceCount;
        if (edgesExpected)
        {
            if (edgeCount != count)
            {
                if (error)
                    *error = "geometry " + std::to_string(gi) +
                             ": edge command.instanceCount " +
                             std::to_string(edgeCount) +
                             " differs from the triangle count " +
                             std::to_string(count);
                return false;
            }
        }
        else if (edgeCount != 0)
        {
            if (error)
                *error = "geometry " + std::to_string(gi) +
                         ": edge command.instanceCount " + std::to_string(edgeCount) +
                         " is non-zero while the edge pass is disabled";
            return false;
        }

        // Rescue segment: the pass-1 and rescued instances share the compact
        // list, so their sum can never exceed the geometry's capacity.
        const uint32_t rescueCount = commands[rescueBase + gi].instanceCount;
        if (count + rescueCount > capacity)
        {
            if (error)
                *error = "geometry " + std::to_string(gi) + ": pass-1 count " +
                         std::to_string(count) + " + rescue count " +
                         std::to_string(rescueCount) + " exceeds the compact-list capacity " +
                         std::to_string(capacity);
            return false;
        }
    }

    // Proxy command: the shared proxy list is bounded by the instance count
    // (one entry per routed instance), so the command cannot exceed it.
    const uint32_t proxyInstances = commands[proxyBase].instanceCount;
    if (proxyInstances > _buffers.instanceCount)
    {
        if (error)
            *error = "proxy command.instanceCount " + std::to_string(proxyInstances) +
                     " exceeds the instance count " +
                     std::to_string(_buffers.instanceCount);
        return false;
    }

    // Transparent scratch segment: the copy pass mirrors commands[order[j]]
    // into a compact list, one entry per transparent geometry. A mismatch
    // means the permutation is stale (wrong slot, stale order buffer, or a
    // command patched after the copy), which would draw the wrong instances.
    std::vector<uint32_t> transOffsets;
    if (_alphaBlend && _buffers.hasTransparency() && !_transparentOrder.empty() &&
        _buffers.transparentCmdSsbo != 0)
    {
        const size_t n = std::min(_transparentOrder.size(),
                                  _buffers.transparentGeometries.size());
        std::vector<DrawElementsIndirectCommand> scratch(n);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.transparentCmdSsbo);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                              static_cast<GLsizeiptr>(n * sizeof(DrawElementsIndirectCommand)),
                              scratch.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        // The per-instance sort rewrites baseInstance to the transparent
        // gather block; read the offset table so the comparison uses the
        // same address space the draw consumed.
        if (_transparentSortUsed && _buffers.transparentOffsetSsbo != 0)
        {
            transOffsets.assign(_buffers.geometryCount, 0);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.transparentOffsetSsbo);
            g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                                  static_cast<GLsizeiptr>(transOffsets.size() * sizeof(uint32_t)),
                                  transOffsets.data());
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        }
        for (size_t j = 0; j < n; ++j)
        {
            const uint32_t g = _transparentOrder[j];
            if (g >= _buffers.geometryCount)
            {
                if (error)
                    *error = "transparent order[" + std::to_string(j) +
                             "] references geometry " + std::to_string(g) +
                             " past the geometry count";
                return false;
            }
            const DrawElementsIndirectCommand& s = scratch[j];
            const DrawElementsIndirectCommand& c = commands[g];
            const uint32_t expectedBase = transOffsets.empty()
                ? c.baseInstance : transOffsets[g];
            if (s.instanceCount != c.instanceCount || s.count != c.count ||
                s.firstIndex != c.firstIndex || s.baseVertex != c.baseVertex ||
                s.baseInstance != expectedBase)
            {
                if (error)
                    *error = "transparent command " + std::to_string(j) +
                             " does not mirror geometry " + std::to_string(g) +
                             " (instanceCount " + std::to_string(s.instanceCount) +
                             " vs " + std::to_string(c.instanceCount) +
                             ", baseInstance " + std::to_string(s.baseInstance) +
                             " vs " + std::to_string(expectedBase) + ")";
                return false;
            }
        }
    }

    // Per-instance transparent sort: the buffer must be far-to-near within
    // every transparent geometry's block. This is the only place the sorted
    // order is observable without a visual A/B; counts above the shader's
    // 4096-record cap (transparent_sort.comp.glsl kMaxSort) are copied
    // unsorted and skipped.
    if (_transparentSortUsed && _buffers.transparentGatherSsbo != 0 &&
        _buffers.transparentInstanceCapacity > 0 && !transOffsets.empty())
    {
        struct GatherRec
        {
            float q[4];
            float t[3];
            float scale;
            uint32_t geometryId;
            uint32_t instanceIndex;
        };
        static_assert(sizeof(GatherRec) == 40, "gather record must stay 40 bytes");
        std::vector<GatherRec> records(_buffers.transparentInstanceCapacity);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.transparentGatherSsbo);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                              static_cast<GLsizeiptr>(records.size() * sizeof(GatherRec)),
                              records.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (std::getenv("FVM_TRANSPARENT_DEBUG") != nullptr)
        {
            size_t multi = 0;
            uint32_t maxCount = 0;
            for (uint32_t g : _buffers.transparentGeometries)
            {
                const uint32_t c = (g < counts.size()) ? counts[g] : 0;
                if (c > 1) ++multi;
                maxCount = std::max(maxCount, c);
            }
            std::printf("[transparent-sort] geometries=%zu multi=%zu maxCount=%u\n",
                        _buffers.transparentGeometries.size(), multi, maxCount);
        }
        for (uint32_t g : _buffers.transparentGeometries)
        {
            const uint32_t count = (g < counts.size()) ? counts[g] : 0;
            if (count == 0) continue;
            const size_t base = transOffsets[g];
            if (base + count > records.size())
            {
                if (error)
                    *error = "transparent sort block for geometry " + std::to_string(g) +
                             " exceeds the sort buffer";
                return false;
            }
            auto dist = [&](uint32_t i) {
                const GatherRec& r = records[base + i];
                const float dx = r.t[0] - _lastCameraPos[0];
                const float dy = r.t[1] - _lastCameraPos[1];
                const float dz = r.t[2] - _lastCameraPos[2];
                return dx * dx + dy * dy + dz * dz;
            };
            // Above the shader's kMaxSort only the NEAREST kMaxSort records
            // are guaranteed sorted: the block is [unsorted far part][sorted
            // near part]. Verify both the exact far-to-near order at the tail
            // and that the far part is at least as distant as the near part.
            const uint32_t kMaxSort = 4096;
            const uint32_t sortedBegin = (count > kMaxSort) ? (count - kMaxSort) : 0;
            for (uint32_t i = 0; i < count; ++i)
            {
                const GatherRec& r = records[base + i];
                if (r.geometryId != g)
                {
                    if (error)
                        *error = "transparent sort block for geometry " + std::to_string(g) +
                                 " contains geometry " + std::to_string(r.geometryId);
                    return false;
                }
            }
            float prev = 1e30f;
            for (uint32_t i = sortedBegin; i < count; ++i)
            {
                const float d = dist(i);
                if (d > prev + 1e-3f * std::max(1.0f, prev))
                {
                    if (error)
                        *error = "transparent sort for geometry " + std::to_string(g) +
                                 " is not far-to-near at instance " + std::to_string(i);
                    return false;
                }
                prev = d;
            }
            if (sortedBegin > 0)
            {
                const float nearestSorted = dist(sortedBegin);
                for (uint32_t i = 0; i < sortedBegin; ++i)
                {
                    if (dist(i) < nearestSorted * (1.0f - 1e-3f))
                    {
                        if (error)
                            *error = "transparent sort for geometry " + std::to_string(g) +
                                     " has a far record inside the near part at " +
                                     std::to_string(i);
                        return false;
                    }
                }
            }
        }
    }

    if (visibleTotal) *visibleTotal = total;
    if (submittedTotal) *submittedTotal = submitted;
    return true;
}

} // namespace gpu
