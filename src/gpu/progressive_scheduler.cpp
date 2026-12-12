#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "progressive_scheduler.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "parallel_sort.h"

namespace gpu {

// Below this many tiles the Taskflow setup costs more than it saves.
constexpr size_t kParallelSortMinTiles = 8192;

// ---------------------------------------------------------------------------
// ProgressiveScheduler
// ---------------------------------------------------------------------------

ProgressiveScheduler::ProgressiveScheduler(const fvm::Model& model, size_t budget)
    : _model(model), _budget(budget)
{
    const fvm::Instance* instances = model.instanceData();
    const size_t count = model.instanceCount();
    if (!instances || count == 0) return;

    uint32_t maxTile = 0;
    for (size_t i = 0; i < count; ++i) maxTile = std::max(maxTile, instances[i].tileId);
    const size_t bucketCount = maxTile + 1;
    _tileActivation.assign(bucketCount, 0);
    _tileOrder.resize(bucketCount);
    _tileInstanceCount.assign(bucketCount, 0);
    _lastVisibleTime.assign(bucketCount, 0.0);
    _tileCenter.assign(bucketCount * 3, 0.0f);
    _tileHalf.assign(bucketCount * 3, 0.0f);
    for (uint32_t t = 0; t <= maxTile; ++t) _tileOrder[t] = t;
    // Precompute per-tile counts once: update() is then O(tiles) instead of O(N).
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t tile = instances[i].tileId;
        if (tile <= maxTile) ++_tileInstanceCount[tile];
    }

    // Bucket extents for eye-distance sorting. With a tile table the AABBs
    // come straight from the file; legacy index-bucket files derive a
    // per-bucket centroid from their instances (half-extent 0 - those
    // buckets span the whole scene, so exact extents buy nothing).
    float sceneDiag2 = 0.0f;
    if (model.tileCount() > 0 && model.tileData())
    {
        const fvm::TileRecord* tiles = model.tileData();
        const size_t records = std::min<size_t>(model.tileCount(), bucketCount);
        float lo[3] = {1e30f, 1e30f, 1e30f};
        float hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t t = 0; t < records; ++t)
        {
            for (int c = 0; c < 3; ++c)
            {
                _tileCenter[t * 3 + c] = 0.5f * (tiles[t].minAabb[c] + tiles[t].maxAabb[c]);
                _tileHalf[t * 3 + c] = 0.5f * (tiles[t].maxAabb[c] - tiles[t].minAabb[c]);
                lo[c] = std::min(lo[c], tiles[t].minAabb[c]);
                hi[c] = std::max(hi[c], tiles[t].maxAabb[c]);
            }
        }
        for (int c = 0; c < 3; ++c)
        {
            const float d = hi[c] - lo[c];
            sceneDiag2 += d * d;
        }
    }
    else
    {
        std::vector<double> sums(bucketCount * 3, 0.0);
        float lo[3] = {1e30f, 1e30f, 1e30f};
        float hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t i = 0; i < count; ++i)
        {
            const uint32_t tile = instances[i].tileId;
            if (tile > maxTile) continue;
            for (int c = 0; c < 3; ++c)
            {
                sums[tile * 3 + c] += instances[i].t[c];
                lo[c] = std::min(lo[c], instances[i].t[c]);
                hi[c] = std::max(hi[c], instances[i].t[c]);
            }
        }
        for (size_t t = 0; t < bucketCount; ++t)
        {
            const double inv = _tileInstanceCount[t] > 0 ? 1.0 / _tileInstanceCount[t] : 0.0;
            for (int c = 0; c < 3; ++c)
                _tileCenter[t * 3 + c] = static_cast<float>(sums[t * 3 + c] * inv);
        }
        for (int c = 0; c < 3; ++c)
        {
            const float d = hi[c] - lo[c];
            sceneDiag2 += d * d;
        }
    }

    // Priority term A (NAVISWORKS_PIPELINE 4.1, P = f(D, A, V)): the tile
    // AABB half-diagonal. Combined with the clamped eye distance it
    // approximates the on-screen angular size that decides which tiles the
    // streaming budget lands on first. Legacy index-bucket files have no
    // half extents (0) and fall back to distance order in the comparator.
    _tileHalfDiag.assign(bucketCount, 0.0f);
    for (size_t t = 0; t < bucketCount; ++t)
    {
        const float hx = _tileHalf[t * 3 + 0];
        const float hy = _tileHalf[t * 3 + 1];
        const float hz = _tileHalf[t * 3 + 2];
        _tileHalfDiag[t] = std::sqrt(hx * hx + hy * hy + hz * hz);
    }

    // Cell grouping for hierarchical activation: 64 consecutive tile ids.
    // Tiles are Morton-ordered by the converter, so consecutive ids are
    // spatially coherent and a cell box is a tight parent bound.
    {
        constexpr size_t kCellTiles = 64;
        _cellCount = (bucketCount + kCellTiles - 1) / kCellTiles;
        _cellCenter.assign(_cellCount * 3, 0.0f);
        _cellHalf.assign(_cellCount * 3, 0.0f);
        _cellPriority.assign(_cellCount, 0.0f);
        _cellOrder.resize(_cellCount);
        _cellInstances.assign(_cellCount, 0u);
        _cellMemberMax.assign(_cellCount, 0.0f);
        _cellSeen.assign(_cellCount, 0u);
        for (size_t c = 0; c < _cellCount; ++c)
        {
            const size_t begin = c * kCellTiles;
            const size_t end = std::min(begin + kCellTiles, bucketCount);
            float lo[3] = {1e30f, 1e30f, 1e30f};
            float hi[3] = {-1e30f, -1e30f, -1e30f};
            for (size_t k = begin; k < end; ++k)
            {
                _cellInstances[c] += _tileInstanceCount[k];
                for (int a = 0; a < 3; ++a)
                {
                    lo[a] = std::min(lo[a], _tileCenter[k * 3 + a] - _tileHalf[k * 3 + a]);
                    hi[a] = std::max(hi[a], _tileCenter[k * 3 + a] + _tileHalf[k * 3 + a]);
                }
            }
            for (int a = 0; a < 3; ++a)
            {
                _cellCenter[c * 3 + a] = 0.5f * (lo[a] + hi[a]);
                _cellHalf[c * 3 + a] = 0.5f * (hi[a] - lo[a]);
            }
            _cellOrder[c] = static_cast<uint32_t>(c);
        }
    }
    _tilePriority.assign(bucketCount, 0.0f);
    _sortKeyA.assign(bucketCount, 0.0f);
    _sortKeyB.assign(bucketCount, 0.0f);
    _sortKeyC.assign(bucketCount, 0.0f);
    _sortBucketArea.assign(bucketCount, 0u);
    _sortBucketCenter.assign(bucketCount, 0u);
    _tileRawArea.assign(bucketCount, 0.0f);

    // Per-tile render-cost estimate for cost-weighted budgeting (triangles).
    // Normalized to "instance-equivalent" units so default budgets keep meaning.
    _tileCost.assign(bucketCount, 0);
    _tileResidency.assign(bucketCount, 0); // Unloaded
    _tileDeferAge.assign(bucketCount, 0);
    _evictCooldown.assign(bucketCount, 0);
    _residentTiles = 0;
    _prefetchedTiles = 0;
    const uint32_t geomCount = static_cast<uint32_t>(model.geometryCount());
    double totalTris = 0.0;
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t tile = instances[i].tileId;
        if (tile > maxTile) continue;
        uint32_t tris = 1;
        // Material weight (texture pipeline): textured materials cost more
        // (sampling + bandwidth), a distinct flat material a little more.
        float matWeight = 1.0f;
        const uint32_t gid = instances[i].geometryId;
        if (gid < geomCount) {
            const auto gv = model.geometry(gid);
            const uint32_t tcount = gv.indexCount / 3u;
            tris = tcount > 1u ? tcount : 1u;
            const uint32_t mid = gv.materialId;
            if (mid < model.materialCount() && model.materialData()[mid].textureId != 0)
                matWeight = 2.0f;
            else if (mid > 0)
                matWeight = 1.25f;
        }
        _tileCost[tile] += static_cast<uint32_t>(static_cast<float>(tris) * matWeight);
        // The normalisation average stays unweighted so the material weight
        // actually shifts relative cost between tiles.
        totalTris += static_cast<double>(tris);
    }
    const double avgTris = (count > 0) ? (totalTris / static_cast<double>(count)) : 1.0;
    const double invAvg = (avgTris > 0.0) ? (1.0 / avgTris) : 1.0;
    for (size_t t = 0; t < bucketCount; ++t)
    {
        // Cost unit ~= one "average" instance worth of triangles.
        const uint32_t inst = _tileInstanceCount[t];
        const uint32_t triEquiv = static_cast<uint32_t>(std::max(1.0, static_cast<double>(_tileCost[t]) * invAvg));
        _tileCost[t] = std::max(inst, triEquiv); // never cheaper than instance count
    }
    _tileBaseCost = _tileCost;          // view-independent part
    _tileActivatedCost.assign(bucketCount, 0);
    _totalCost = 0;
    for (uint32_t c : _tileCost) _totalCost += c;
    _activeCost = 0;

    // Re-sort when the eye moves beyond 5% of the scene diagonal: below that
    // threshold the priority order barely changes and skipping the
    // O(T log T) sort keeps the per-frame cost flat.
    _resortRadiusSq = 0.05f * 0.05f * sceneDiag2;
    if (_resortRadiusSq <= 0.0f) _resortRadiusSq = 1e-6f;
}

void ProgressiveScheduler::setViewProjection(const float viewProj[16], int viewportWidth,
                                             int viewportHeight)
{
    if (!viewProj || viewportWidth <= 0 || viewportHeight <= 0)
    {
        _hasViewProj = false;
        _hasFrustum = false;
        return;
    }
    // The viewer calls this every frame. Only an actual change of matrix or
    // viewport may invalidate the priority order - otherwise a static camera
    // would re-sort ~10k tiles every frame for nothing.
    const bool unchanged = _hasViewProj && _viewportW == viewportWidth &&
                           _viewportH == viewportHeight &&
                           std::memcmp(_viewProj, viewProj, sizeof(float) * 16) == 0;
    std::memcpy(_viewProj, viewProj, sizeof(float) * 16);
    _viewportW = viewportWidth;
    _viewportH = viewportHeight;
    _hasViewProj = true;

    // Gribb-Hartmann planes from the row vectors of the column-major matrix.
    // Same 6-plane convention as tile_cull.comp.glsl, so "outside the
    // frustum" means exactly the same thing on the streaming side and on the
    // GPU cull side.
    const float* m = _viewProj;
    const float r0[4] = {m[0], m[4], m[8], m[12]};
    const float r1[4] = {m[1], m[5], m[9], m[13]};
    const float r2[4] = {m[2], m[6], m[10], m[14]};
    const float r3[4] = {m[3], m[7], m[11], m[15]};
    for (int p = 0; p < 6; ++p)
    {
        float* dst = &_frustum[p * 4];
        for (int c = 0; c < 4; ++c)
        {
            switch (p)
            {
            case 0: dst[c] = r3[c] + r0[c]; break; // left
            case 1: dst[c] = r3[c] - r0[c]; break; // right
            case 2: dst[c] = r3[c] + r1[c]; break; // bottom
            case 3: dst[c] = r3[c] - r1[c]; break; // top
            case 4: dst[c] = r3[c] + r2[c]; break; // near
            default: dst[c] = r3[c] - r2[c]; break; // far
            }
        }
        const float len = std::sqrt(dst[0] * dst[0] + dst[1] * dst[1] + dst[2] * dst[2]);
        if (len > 1e-9f)
        {
            dst[0] /= len;
            dst[1] /= len;
            dst[2] /= len;
            dst[3] /= len;
        }
    }
    _hasFrustum = true;
    // A different projection means the previous priority order describes a
    // different view; force a rebuild on the next update().
    if (!unchanged)
        _orderValid = false;
}

void ProgressiveScheduler::setTileIoPending(const std::vector<uint8_t>* pending)
{
    if (!pending || pending->empty())
    {
        _tileIoPending.clear();
        _hasTileIoPending = false;
        return;
    }
    _tileIoPending.assign(_tileActivation.size(), 0);
    const size_t n = std::min(_tileIoPending.size(), pending->size());
    for (size_t t = 0; t < n; ++t)
        _tileIoPending[t] = (*pending)[t] ? 1 : 0;
    _hasTileIoPending = true;
}

void ProgressiveScheduler::setTileCoverage(const std::vector<uint8_t>* coverage)
{
    if (!coverage || coverage->empty())
    {
        _tileCoverage.clear();
        _hasTileCoverage = false;
        return;
    }
    _tileCoverage.assign(_tileActivation.size(), 8);
    const size_t n = std::min(_tileCoverage.size(), coverage->size());
    for (size_t t = 0; t < n; ++t) _tileCoverage[t] = (*coverage)[t];
    _hasTileCoverage = true;
}

void ProgressiveScheduler::setTileDrawn(const std::vector<uint32_t>* drawn)
{
    if (!drawn || drawn->empty())
    {
        _tileDrawnCounts.clear();
        return;
    }
    _tileDrawnCounts.assign(_tileActivation.size(), 0u);
    const size_t n = std::min(_tileDrawnCounts.size(), drawn->size());
    for (size_t t = 0; t < n; ++t) _tileDrawnCounts[t] = (*drawn)[t];
}

void ProgressiveScheduler::setTileOcclusionMask(const std::vector<uint8_t>* mask)
{
    if (!mask || mask->empty())
    {
        _tileOcclusionMask.clear();
        _hasOcclusionMask = false;
        return;
    }
    // Sized to the scheduler's bucket space (instance tileIds), not the
    // incoming mask: files can carry more tile records than referenced
    // buckets. Missing entries default to visible - a tile is only ever
    // deferred on positive occlusion evidence.
    const size_t tiles = _tileActivation.size();
    _tileOcclusionMask.assign(tiles, 1);
    const size_t n = std::min(tiles, mask->size());
    for (size_t t = 0; t < n; ++t)
        _tileOcclusionMask[t] = (*mask)[t] ? 1 : 0;
    _hasOcclusionMask = true;
}

const std::vector<uint8_t>& ProgressiveScheduler::update(const float eye[3])
{
    ++_frameIndex;
    _nowSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // Reactivation cooldowns armed by hard-cap evictions (see the reclaim
    // pass): a tile stays out for the configured number of updates. Skipped
    // entirely while no cooldown is pending (the common case).
    if (_evictCooldownPending > 0)
    {
        for (uint32_t& cd : _evictCooldown)
        {
            if (cd == 0) continue;
            if (--cd == 0) --_evictCooldownPending;
        }
    }
    // Tiles inside the frustum are "recently seen": the eviction pass must
    // never reclaim one that is on screen right now. The timestamps are only
    // consumed by the FVM_EVICT_DEBUG diagnostics (when over the cap the
    // eviction grace is 0 anyway), so the O(T) loop runs only with the debug
    // flag instead of every frame.
    static const bool evictDebug = std::getenv("FVM_EVICT_DEBUG") != nullptr;
    if (evictDebug && _hasViewProj)
    {
        const size_t tiles = _tilePriority.size();
        for (size_t t = 0; t < tiles; ++t)
            if (_tilePriority[t] > 0.0f)
                _lastVisibleTime[t] = _nowSeconds;
    }
    // Per-update eye movement (the resort's `_lastEye` is throttled): the
    // moving-cull compares it with each tile's world size.
    float eyeStep = 0.0f;
    if (_prevFrameEyeValid)
    {
        const float sx = eye[0] - _prevFrameEye[0];
        const float sy = eye[1] - _prevFrameEye[1];
        const float sz = eye[2] - _prevFrameEye[2];
        eyeStep = std::sqrt(sx * sx + sy * sy + sz * sz);
    }
    _prevFrameEye[0] = eye[0];
    _prevFrameEye[1] = eye[1];
    _prevFrameEye[2] = eye[2];
    _prevFrameEyeValid = true;
    const float dx = eye[0] - _lastEye[0];
    const float dy = eye[1] - _lastEye[1];
    const float dz = eye[2] - _lastEye[2];
    const bool eyeMoved = dx * dx + dy * dy + dz * dz > _resortRadiusSq;
    // Throttle: continuous motion exceeds the radius threshold every frame;
    // re-sorting at most every _resortMinFrames updates keeps the O(T log T)
    // cost bounded without starving the order (the eye delta accumulates
    // until the next allowed sort).
    const bool resortThrottled = _orderValid &&
        (_frameIndex - _lastResortFrame) < _resortMinFrames;
    if (!_orderValid || (eyeMoved && !resortThrottled))
    {
        if (evictDebug && (_frameIndex % 60) == 0)
            std::printf("[resort] frame=%llu tiles=%zu\n",
                        (unsigned long long)_frameIndex, _tileOrder.size());
        _lastEye[0] = eye[0];
        _lastEye[1] = eye[1];
        _lastEye[2] = eye[2];

        // NAVISWORKS_PIPELINE 4.1: P = f(D, A, V), and objects completely
        // outside the frustum are culled outright. V is the AABB-vs-frustum
        // p-vertex test (identical to the GPU tile pass); A is the projected
        // AABB area in pixels, because that is what the user actually sees -
        // a nearby tile that covers 20 px must not outrank a large wall.
        // Tiles that fail V get priority 0: they never consume the frame
        // budget while navigating, only during the idle backfill.
        //
        // Corners on the wrong side of w = 0 are behind the eye: if all eight
        // are, the tile cannot be seen; if only some are, the camera straddles
        // it and it must load first, hence the deliberately huge area.
        if (_hasViewProj)
        {
            const float* m = _viewProj;
            const float halfW = 0.5f * static_cast<float>(_viewportW);
            const float halfH = 0.5f * static_cast<float>(_viewportH);
            const size_t tiles = _tileCenter.size() / 3;

            // Projects one box (center/half, 3 floats each) to the screen.
            // Returns false when it is outside the frustum or fully behind the
            // eye; otherwise *outArea is the clamped AABB rectangle area and
            // *outCenterKey the foveation factor (1 = screen center).
            auto projectBox = [&](const float* center, const float* half,
                                  float* outArea, float* outCenterKey) -> bool
            {
                if (_hasFrustum)
                {
                    for (int p = 0; p < 6; ++p)
                    {
                        const float* pl = &_frustum[p * 4];
                        const float x = center[0] + (pl[0] >= 0.0f ? half[0] : -half[0]);
                        const float y = center[1] + (pl[1] >= 0.0f ? half[1] : -half[1]);
                        const float z = center[2] + (pl[2] >= 0.0f ? half[2] : -half[2]);
                        if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < 0.0f)
                            return false;
                    }
                }
                float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                int behind = 0;
                for (int corner = 0; corner < 8; ++corner)
                {
                    const float x = center[0] + ((corner & 1) ? half[0] : -half[0]);
                    const float y = center[1] + ((corner & 2) ? half[1] : -half[1]);
                    const float z = center[2] + ((corner & 4) ? half[2] : -half[2]);
                    const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
                    const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
                    float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                    if (cw <= 1e-5f)
                    {
                        ++behind;
                        cw = 1e-5f;
                    }
                    float px = (cx / cw) * halfW;
                    float py = (cy / cw) * halfH;
                    const float padX = halfW * 1.2f;
                    const float padY = halfH * 1.2f;
                    px = std::max(-padX, std::min(padX, px));
                    py = std::max(-padY, std::min(padY, py));
                    minX = std::min(minX, px);
                    maxX = std::max(maxX, px);
                    minY = std::min(minY, py);
                    maxY = std::max(maxY, py);
                }
                if (behind == 8) return false;
                *outArea = std::max((maxX - minX) * (maxY - minY), 1e-3f);
                *outCenterKey = 0.0f;
                const float ccx = m[0] * center[0] + m[4] * center[1] + m[8] * center[2] + m[12];
                const float ccy = m[1] * center[0] + m[5] * center[1] + m[9] * center[2] + m[13];
                const float ccw = m[3] * center[0] + m[7] * center[1] + m[11] * center[2] + m[15];
                if (ccw > 1e-5f)
                {
                    const float nx = ccx / ccw;
                    const float ny = ccy / ccw;
                    const float r = std::min(1.0f, std::sqrt(nx * nx + ny * ny) * 0.70710678f);
                    *outCenterKey = 1.0f - r;
                }
                return true;
            };

            // Per-tile priority with the coverage weight (the O(T) heavy part).
            auto computeTilePriority = [&](size_t t)
            {
                float area = 0.0f, centerKey = 0.0f;
                if (!projectBox(&_tileCenter[t * 3], &_tileHalf[t * 3], &area, &centerKey))
                {
                    _tilePriority[t] = 0.0f;
                    _sortKeyC[t] = 0.0f;
                    return;
                }
                _tileRawArea[t] = area;
                float coverageW = 1.0f;
                if (_coveragePriority)
                {
                    if (_coverageFromDrawn && t < _tileDrawnCounts.size())
                    {
                        const float total = float(std::max(_tileInstanceCount[t], 1u));
                        coverageW = 0.25f + 0.75f *
                            std::min(1.0f, float(_tileDrawnCounts[t]) / total);
                    }
                    else if (_hasTileCoverage && t < _tileCoverage.size())
                    {
                        coverageW = 0.25f + 0.75f * (float(_tileCoverage[t]) * 0.125f);
                    }
                }
                _tilePriority[t] = area * coverageW;
                _sortKeyC[t] = centerKey;
            };

            if (_hierActivation)
            {
                // Hierarchical activation: project the cell boxes once, walk
                // the cells by priority and only compute the member tiles of
                // visited cells. The unvisited remainder keeps the previous
                // order (and its one-frame-old priorities), which is correct:
                // the activation walk simply continues there if the budget is
                // not exhausted.
                for (size_t c = 0; c < _cellCount; ++c)
                {
                    float area = 0.0f, centerKey = 0.0f;
                    const bool visible = projectBox(&_cellCenter[c * 3], &_cellHalf[c * 3],
                                                    &area, &centerKey);
                    // Observed member priority once the cell has been visited;
                    // the box area only seeds the first order.
                    _cellPriority[c] = !visible ? 0.0f
                        : (_cellSeen[c] ? _cellMemberMax[c] : area);
                }
                std::sort(_cellOrder.begin(), _cellOrder.end(),
                          [&](uint32_t a, uint32_t b) {
                    if (_cellPriority[a] != _cellPriority[b])
                        return _cellPriority[a] > _cellPriority[b];
                    return a < b;
                });
                constexpr size_t kCellTiles = 64;
                const size_t limitCost = std::max<size_t>(_budget, _activeCostCap);
                std::vector<uint32_t> oldOrder = _tileOrder;
                std::vector<uint8_t>& visited = _visitedScratch;
                visited.assign(tiles, 0);
                _tileFresh.assign(tiles, 0);
                _cellMembers.assign(tiles, 0);
                _cellCursor.assign(_cellCount, 0);
                _cellRefined.assign(_cellCount, 0);
                _cellHeap.clear();
                _cellHeap.reserve(_cellCount);
                const auto heapCmp = [](const std::pair<float, uint32_t>& a,
                                        const std::pair<float, uint32_t>& b) {
                    if (a.first != b.first) return a.first < b.first;
                    return a.second > b.second;
                };
                // Upper bound for every visible cell: its box area.
                for (uint32_t c = 0; c < _cellCount; ++c)
                    if (_cellPriority[c] > 0.0f)
                        _cellHeap.emplace_back(_cellPriority[c], c);
                std::make_heap(_cellHeap.begin(), _cellHeap.end(), heapCmp);
                _tileOrder.clear();
                _tileOrder.reserve(tiles);
                _cellsVisited = 0;
                size_t potential = 0;
                while (!_cellHeap.empty())
                {
                    std::pop_heap(_cellHeap.begin(), _cellHeap.end(), heapCmp);
                    const std::pair<float, uint32_t> top = _cellHeap.back();
                    _cellHeap.pop_back();
                    const uint32_t c = top.second;
                    const size_t begin = static_cast<size_t>(c) * kCellTiles;
                    const size_t finish = std::min(begin + kCellTiles, tiles);
                    if (!_cellRefined[c])
                    {
                        // First touch: compute this cell's member priorities
                        // and sort them. Cells the merge never reaches are
                        // never computed - that is the saving.
                        _cellRefined[c] = 1;
                        ++_cellsVisited;
                        for (size_t k = begin; k < finish; ++k)
                        {
                            computeTilePriority(k);
                            visited[k] = 1;
                            if (k < _tileFresh.size()) _tileFresh[k] = 1;
                            _cellMembers[k] = static_cast<uint32_t>(k);
                        }
                        std::sort(_cellMembers.begin() + begin, _cellMembers.begin() + finish,
                                  [&](uint32_t a, uint32_t b) {
                            if (_tilePriority[a] != _tilePriority[b])
                                return _tilePriority[a] > _tilePriority[b];
                            if (_sortKeyC[a] != _sortKeyC[b]) return _sortKeyC[a] > _sortKeyC[b];
                            return a < b;
                        });
                        potential += _cellInstances[c];
                        _cellCursor[c] = 0;
                    }
                    // Emit the cell's best pending tile, then re-queue the cell
                    // with its next one. This is a k-way merge: the emitted
                    // order is the true priority order over refined cells.
                    const uint32_t memBegin = static_cast<uint32_t>(begin);
                    const uint32_t memEnd = static_cast<uint32_t>(finish);
                    const uint32_t idx = memBegin + _cellCursor[c];
                    if (idx < memEnd)
                    {
                        const uint32_t v = _cellMembers[idx];
                        _tileOrder.push_back(v);
                        ++_cellCursor[c];
                        if (memBegin + _cellCursor[c] < memEnd)
                        {
                            const uint32_t next = _cellMembers[memBegin + _cellCursor[c]];
                            _cellHeap.emplace_back(_tilePriority[next], c);
                            std::push_heap(_cellHeap.begin(), _cellHeap.end(), heapCmp);
                        }
                    }
                    if (potential >= limitCost && _tileOrder.size() > 0)
                    {
                        // The refined cells already cover the working set;
                        // stop refining further cells.
                        if (!_cellHeap.empty() && _cellHeap.front().first <= 0.0f) break;
                    }
                }
                for (uint32_t v : oldOrder)
                    if (v < visited.size() && !visited[v]) _tileOrder.push_back(v);
                _orderValid = true;
                _lastResortFrame = _frameIndex;
            }
            else
            {
                for (size_t t = 0; t < tiles; ++t) computeTilePriority(t);
                _tileFresh.assign(tiles, 1);
            }
        }

        // Center coverage telemetry: area inside the central fraction of the
        // screen, split by activation state. Uses the raw priority value
        // (projected AABB area) as the weight.
        {
            _centerVisibleArea = 0.0f;
            _centerActiveArea = 0.0f;
            float visAll = 0.0f, actAll = 0.0f;
            const float lim = _centerCoverageFrac;
            for (size_t t = 0; t < _tilePriority.size(); ++t)
            {
                if (_tilePriority[t] <= 0.0f) continue;
                // Unweighted metric: raw area x proxy coverage, independent of
                // the ordering weight under test.
                const float covF = (_hasTileCoverage && t < _tileCoverage.size())
                    ? float(_tileCoverage[t]) * 0.125f : 1.0f;
                const float w = (t < _tileRawArea.size() ? _tileRawArea[t] : 0.0f) * covF;
                visAll += w;
                if (_tileActivation[t]) actAll += w;
                if (_sortKeyC[t] < 1.0f - lim) continue; // outside the center square
                _centerVisibleArea += _tilePriority[t];
                if (_tileActivation[t]) _centerActiveArea += _tilePriority[t];
            }
            _centerCoverage = _centerVisibleArea > 0.0f
                ? _centerActiveArea / _centerVisibleArea : 0.0f;
            _coverageActive = visAll > 0.0f ? actAll / visAll : 0.0f;
        }
        if (!_hierActivation)
        {
        // Precompute the sort keys once: O(T) heavy math, then every one of
        // the O(T log T) comparisons is two array reads. Order: projected
        // area bucket (8 per octave, ~12%), then screen-center factor,
        // then exact area, then angular size (halfDiag^2 / distance^2),
        // then tile id.
        const size_t keyTiles = _tileCenter.size() / 3;
        for (size_t t = 0; t < keyTiles; ++t)
        {
            _sortKeyA[t] = _hasViewProj ? _tilePriority[t] : 0.0f;
            float d2 = 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                const float v = std::max(std::fabs(eye[c] - _tileCenter[t * 3 + c]) - _tileHalf[t * 3 + c], 0.0f);
                d2 += v * v;
            }
            const float h = _tileHalfDiag[t];
            // h>0: angular-size key; h==0 (legacy buckets): -distance^2 so a
            // plain descending sort keeps the nearest first.
            _sortKeyB[t] = h > 0.0f ? (h * h) / (d2 + 1e-6f) : -d2;
            if (_centerPriority)
            {
                const float area = std::max(_sortKeyA[t], 0.0f);
                // 8 buckets per octave (~12% area resolution) so near-equal
                // tiles tie and the center key can order them.
                _sortBucketArea[t] = static_cast<uint32_t>(std::min(9999.0f,
                    std::max(0.0f, std::log2(area + 1.0f) * 8.0f)));
                _sortBucketCenter[t] = static_cast<uint32_t>(
                    std::min(1.0f, std::max(0.0f, _sortKeyC[t])) * 9999.0f);
            }
            else
            {
                _sortBucketArea[t] = 0u;
                _sortBucketCenter[t] = 0u;
            }
        }
        const auto tileCmp = [this](uint32_t a, uint32_t b) {
            if (_centerPriority)
            {
                const uint32_t ba = _sortBucketArea[a];
                const uint32_t bb = _sortBucketArea[b];
                if (ba != bb) return ba > bb;
                const uint32_t ca = _sortBucketCenter[a];
                const uint32_t cb = _sortBucketCenter[b];
                if (ca != cb) return ca > cb;
            }
            const float pa = _sortKeyA[a];
            const float pb = _sortKeyA[b];
            if (pa != pb) return pa > pb;
            const float sa = _sortKeyB[a];
            const float sb = _sortKeyB[b];
            if (sa != sb) return sa > sb;
            return a < b;
        };
        // Frustum-restricted order: only on-screen tiles need a real sort.
        // Off-screen tiles have priority 0, are never activated while
        // navigating (the walk stops at the first one) and only matter to the
        // idle backfill, which is happy with id order. At a fit view every
        // tile is visible, so this costs nothing there; interior views sort a
        // small fraction of the tiles. FVM_FULL_TILE_SORT=1 forces the old
        // full sort for A/B.
        static const bool fullTileSort = std::getenv("FVM_FULL_TILE_SORT") != nullptr;
        if (_hasViewProj && !fullTileSort)
        {
            _visibleTileScratch.clear();
            _visibleTileScratch.reserve(keyTiles);
            for (size_t t = 0; t < keyTiles; ++t)
                if (_sortKeyA[t] > 0.0f) _visibleTileScratch.push_back(static_cast<uint32_t>(t));
            // Everything visible (the fit view): sort in place, no extra pass.
            if (_visibleTileScratch.size() == keyTiles)
            {
                parallelSort(_tileOrder.begin(), _tileOrder.end(), tileCmp,
                             kParallelSortMinTiles);
            }
            else
            {
                parallelSort(_visibleTileScratch.begin(), _visibleTileScratch.end(), tileCmp,
                             kParallelSortMinTiles);
                size_t w = 0;
                for (uint32_t v : _visibleTileScratch) _tileOrder[w++] = v;
                for (size_t t = 0; t < keyTiles; ++t)
                    if (_sortKeyA[t] <= 0.0f) _tileOrder[w++] = static_cast<uint32_t>(t);
            }
        }
        else
        {
            parallelSort(_tileOrder.begin(), _tileOrder.end(), tileCmp,
                         kParallelSortMinTiles);
        }
        _orderValid = true;
        _lastResortFrame = _frameIndex;
        }

        // Cost re-weighting (cost-weighted mode only): GPU cost of a tile is
        // vertex work (the view-independent base) plus fragment work roughly
        // proportional to its projected pixel area. alpha calibrates the area
        // term so both terms are equal in aggregate - no arbitrary constant,
        // and totalCost stays in the same order of magnitude as before.
        if (_costWeightedBudget && _tileBaseCost.size() == _tileCost.size() &&
            _tileActivatedCost.size() == _tileCost.size())
        {
            double sumBase = 0.0, sumArea = 0.0;
            for (size_t t = 0; t < _tileBaseCost.size(); ++t)
            {
                sumBase += _tileBaseCost[t];
                sumArea += std::max(_tilePriority[t], 0.0f);
            }
            const double alpha = sumArea > 0.0 ? sumBase / sumArea : 0.0;
            _totalCost = 0;
            for (size_t t = 0; t < _tileCost.size(); ++t)
            {
                const double area = std::max(_tilePriority[t], 0.0f);
                _tileCost[t] = _tileBaseCost[t] +
                               static_cast<uint32_t>(alpha * area);
                _totalCost += _tileCost[t];
            }
        }
    }

    // Priority traversal, restarted from the top of the order every frame -
    // exactly NAVISWORKS_PIPELINE 4.1: walk in priority order and stop when
    // the frame budget is exhausted. A saved cursor is wrong here: after a
    // re-sort the highest-priority tiles are at the front again, so a cursor
    // left behind them would starve the region the user just turned to (the
    // "move the view there and it stays empty" bug). Re-walking is cheap -
    // active tiles are a boolean test, and the budget counts only new
    // instances.
    //
    // While navigating (_backfill == false) the walk stops at the first
    // frustum-rejected tile: off-screen geometry is culled outright instead
    // of competing for the budget. Once the camera is idle, the same walk
    // continues through them and backfills the model.
    //
    // Occlusion-informed ordering (PARITY_ROADMAP 8.2 P0, round 26): with a
    // hint present the budget is spent in TWO ordered passes over the same
    // priority order - pass 1 activates tiles the Hi-Z mask reports visible,
    // pass 2 takes the masked-out rest. The mask REORDERS, it never drops:
    // every tile is still visited, so backfill always completes the whole
    // model. Hard-gating candidates on the mask instead is the documented
    // starvation anti-pattern - occlusion masks flip abruptly from frame to
    // frame, and dropping candidates on them starves whatever region the
    // user turns to next (Cesium semantics: stop refinement, not cull).
    // Without a hint the walk is the original single pass, unchanged.
    size_t activated = 0;
    size_t activatedCost = 0;
    bool capReached = false;
    _movingCulled = 0;
    // Set when the sustained cap skipped a tile that is ON SCREEN: the reclaim
    // pass then evicts stale off-screen tiles so the visible region can stream
    // in. Without it a cap frozen exactly at activeCost deadlocks - no tile can
    // activate and nothing is over cap, so nothing is ever evicted.
    _capBlockedOnScreen = false;
    const int passes = _hasOcclusionMask ? 2 : 1;
    // Attempts one activation with the shared budget/cap rules. Returns true
    // when the tile was activated.
    auto tryActivate = [&](uint32_t tile, bool countCapBlock) -> bool {
        if (_tileActivation[tile]) return false;
        if (tile < _evictCooldown.size() && _evictCooldown[tile] > 0) return false;
        if (_hardMaxActive && _maxActive > 0 && _activeInstances >= _maxActive)
            return false;
        if (_maxActive > 0 && _activeInstances >= _maxActive &&
            (!_hasViewProj || _tilePriority[tile] <= 0.0f))
            return false;
        const uint32_t inst = _tileInstanceCount[tile];
        uint32_t cost = (_costWeightedBudget && tile < _tileCost.size() && _tileCost[tile] > 0)
            ? _tileCost[tile] : inst;
        // IO term: the tile's instance chunks are not resident, so this
        // activation will compete for the shared upload budget. Charge a 50%
        // penalty so resident tiles win ties under a capped pool.
        if (_hasTileIoPending && tile < _tileIoPending.size() && _tileIoPending[tile])
            cost += std::max(cost / 2u, 1u);
        // Sustained active-set cap: a tile that does not fit is skipped (not a
        // hard stop) - later tiles in priority order may be cheaper and fit.
        if (_activeCostCap > 0 && _activeCost + cost > _activeCostCap)
        {
            if (countCapBlock && _hasViewProj && tile < _tilePriority.size() &&
                _tilePriority[tile] > 0.0f)
                _capBlockedOnScreen = true;
            return false;
        }
        _tileActivation[tile] = 1;
        if (tile < _tileActivatedCost.size()) _tileActivatedCost[tile] = cost;
        activated += inst;
        activatedCost += cost;
        _activeCost += cost;
        _activeInstances += inst;
        ++_activeTiles;
        if (tile < _tileResidency.size())
        {
            if (_tileResidency[tile] == 1)
            {
                if (_prefetchedTiles > 0) --_prefetchedTiles;
                ++_prefetchHits; // prefetched pages were actually used
            }
            _tileResidency[tile] = 2;
            ++_residentTiles;
        }
        return true;
    };

    // Selected tiles first: the user explicitly picked them, so they should not
    // wait behind higher-priority geometry under a tight cap. Same budget and
    // cap rules as the priority walk (an oversized or off-screen tile can
    // still be rejected). The viewer supplies the tile list from the
    // selection mask; empty = off.
    if (_selectPriority)
    {
        for (uint32_t tile : _selectedTiles)
        {
            if (tile >= _tileActivation.size()) continue;
            if (_tileActivation[tile]) continue;
            tryActivate(tile, /*countCapBlock=*/false);
        }
    }

    // Once every instance is active there is nothing to activate: skip the
    // O(T) walk entirely (the steady state of a fully streamed model).
    for (int pass = 0; pass < passes && _activeInstances < _model.instanceCount(); ++pass)
    {
        for (size_t i = 0; i < _tileOrder.size() && activatedCost < _budget; ++i)
        {
            const uint32_t tile = _tileOrder[i];
            if (_tileActivation[tile]) continue;
            // Recently evicted under the hard cap: hold it out until the
            // cooldown expires instead of immediately re-activating it.
            if (tile < _evictCooldown.size() && _evictCooldown[tile] > 0) continue;
            // Strict cap: at the cap no new tile may join; eviction frees
            // room when the priority walk would otherwise keep growing.
            if (_hardMaxActive && _maxActive > 0 && _activeInstances >= _maxActive)
                break;
            // 2-phase HZB scheduling: masked-out tiles are deferred (candidate set),
            // not dropped. When a fresh pyramid marks them visible they are
            // naturally picked in pass 1 on the next update() = candidate rescue.
            // With rescue enabled, a tile deferred for too long is promoted to
            // pass 1 even if the (possibly stale) mask still says occluded.
            const bool rescued = _occlusionRescueFrames > 0 &&
                                 tile < _tileDeferAge.size() &&
                                 _tileDeferAge[tile] >= _occlusionRescueFrames;
            const bool maskedOut = _hasOcclusionMask && _tileOcclusionMask[tile] == 0 && !rescued;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f)
            {
                // A stale tail entry may just not have been re-evaluated this
                // re-sort (hierarchical activation): skip it instead of
                // stopping, otherwise the working set under-fills.
                if (tile < _tileFresh.size() && _tileFresh[tile] == 0) continue;
                break;
            }
            // Hierarchical mode never activates a tile whose priority was not
            // recomputed this re-sort: it may be anything from many frames ago.
            if (_hierActivation && tile < _tileFresh.size() && _tileFresh[tile] == 0)
                continue;
            const bool deferred = maskedOut;
            if (pass == 0 ? deferred : !deferred) continue;
            // Moving-cull: the camera travelled further this update than the
            // tile is wide, so it will likely be gone when its data arrives.
            // Skipped (not dropped): backfill activates it once motion slows.
            if (_cullWhileMoving && !_backfill && eyeStep > 0.0f &&
                tile < _tileHalfDiag.size())
            {
                const float diameter = std::max(2.0f * _tileHalfDiag[tile], 1.0f);
                if (_cullMovingMult * eyeStep / diameter >= 1.0f)
                {
                    ++_movingCulled;
                    continue;
                }
            }
            // Sustained active-set cap: a tile that does not fit is skipped
            // (not a hard stop) - later tiles in priority order may be cheaper
            // and still fit.
            if (!tryActivate(tile, /*countCapBlock=*/true) &&
                _activeCostCap > 0 && _activeCost + _tileInstanceCount[tile] > _activeCostCap)
                capReached = true;
        }
        if (capReached || activatedCost >= _budget) break;
    }
    _selectedActive = 0;
    for (uint32_t tile : _selectedTiles)
        if (tile < _tileActivation.size() && _tileActivation[tile]) ++_selectedActive;

    // Defer-age bookkeeping for occlusion rescue: inactive tiles the mask
    // still reports occluded age by one update; anything activated or
    // reported visible resets. Ages saturate at the rescue threshold so a
    // promoted tile stays promoted until the mask changes or it activates.
    if (_hasOcclusionMask && _occlusionRescueFrames > 0 && !_tileDeferAge.empty())
    {
        const uint32_t saturation = _occlusionRescueFrames;
        const size_t tiles = std::min(_tileDeferAge.size(), _tileOcclusionMask.size());
        for (size_t t = 0; t < tiles; ++t)
        {
            if (!_tileActivation[t] && _tileOcclusionMask[t] == 0)
                _tileDeferAge[t] = std::min(_tileDeferAge[t] + 1, saturation);
            else
                _tileDeferAge[t] = 0;
        }
    }

#ifdef _WIN32
    // Predictive IO (out-of-core assist): prefetch upcoming inactive tile
    // instance ranges into RAM so the next activation doesn't page-fault on the
    // mmap. Best-effort, bounded (small fixed window).
    // Throttled: PrefetchVirtualMemory is a syscall and the touched pages stay
    // resident, so re-issuing every update only burns CPU. Skip once complete.
    if (_model.instanceData() && _model.tileData() &&
        _activeInstances < _model.instanceCount() && _prefetchCountdown == 0)
    {
        _prefetchCountdown = 4;
        WIN32_MEMORY_RANGE_ENTRY entries[8];
        uint32_t ids[8] = {};
        ULONG n = 0;
        for (size_t i = 0; i < _tileOrder.size() && n < 8; ++i)
        {
            const uint32_t tile = _tileOrder[i];
            if (_tileActivation[tile]) continue;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f) break;
            const auto* rec = _model.tileData() + tile;
            if (rec->instanceCount == 0) continue;
            entries[n].VirtualAddress = const_cast<fvm::Instance*>(_model.instanceData() + rec->instanceOffset);
            entries[n].NumberOfBytes = static_cast<SIZE_T>(rec->instanceCount) * sizeof(fvm::Instance);
            ids[n] = tile;
            if (tile < _tileResidency.size() && _tileResidency[tile] == 0) { _tileResidency[tile] = 1; ++_prefetchedTiles; }
            ++n;
        }
        // Failure fallback: the Prefetched marks were optimistic; if the
        // syscall fails, roll them back so the residency state machine never
        // claims pages that were not warmed (FVM_PREFETCH_FAIL_TEST forces the
        // failure path for verification).
        static const bool prefetchFailTest = std::getenv("FVM_PREFETCH_FAIL_TEST") != nullptr;
        if (n > 0 && (prefetchFailTest ||
                      !PrefetchVirtualMemory(GetCurrentProcess(), n, entries, 0)))
        {
            for (ULONG k = 0; k < n; ++k)
            {
                const uint32_t tile = ids[k];
                if (tile < _tileResidency.size() && _tileResidency[tile] == 1)
                {
                    _tileResidency[tile] = 0;
                    if (_prefetchedTiles > 0) --_prefetchedTiles;
                }
            }
        }
    }
    else if (_prefetchCountdown > 0)
    {
        --_prefetchCountdown;
    }
#endif

    // Telemetry for the deferred backlog (inactive tiles currently carrying
    // mask==0) and the IO-pending backlog (inactive tiles whose chunks are not
    // resident): one fused pass, skipped when neither hint is set.
    _occludedDeferred = 0;
    _ioPendingTiles = 0;
    if (_hasOcclusionMask || _hasTileIoPending)
    {
        const size_t tiles = _tileActivation.size();
        const size_t occ = _hasOcclusionMask ? std::min(tiles, _tileOcclusionMask.size()) : 0;
        const size_t io = _hasTileIoPending ? std::min(tiles, _tileIoPending.size()) : 0;
        for (size_t t = 0; t < tiles; ++t)
        {
            if (_tileActivation[t]) continue;
            if (t < occ && _tileOcclusionMask[t] == 0) ++_occludedDeferred;
            if (t < io && _tileIoPending[t]) ++_ioPendingTiles;
        }
    }
    // 2-phase HZB candidates: same deferred set (stale-HZB rejects) that will be
    // rescued automatically when the refreshed mask marks them visible.
    _occlusionCandidates = _occludedDeferred;

    // Reclaim: bound the working set by deactivating tiles that are off
    // screen and have been for a while. Visible tiles never leave, so the
    // image cannot change; when the camera returns, they stream back in
    // through the normal priority walk. This is what keeps a long orbit over
    // a 10M model from activating every tile it flies past.
    _evictedLastUpdate = 0;
    // A cap-blocked on-screen tile counts as over-cap: evicting stale
    // off-screen tiles is the only way it can ever activate.
    const bool overCostCap = (_activeCostCap > 0 &&
                              (_activeCost > _activeCostCap || _capBlockedOnScreen));
    const bool overCap = (_maxActive > 0 && _activeInstances > _maxActive) || overCostCap;
    // Hard-cap mode (or any over-cap situation): drop grace to 0 so the cap is
    // actually enforced under motion (otherwise orbit keeps tiles "recent" and
    // nothing is evictable). On-screen tiles remain protected to avoid popping.
    const double graceSeconds = (_hardMaxActive || overCap) ? 0.0 : 3.0;
    const size_t maxEvictionsPerUpdate = (_hardMaxActive || overCap) ? 8192 : 1024;
    if (evictDebug && (_frameIndex % 60) == 0)
    {
        size_t off = 0, cand = 0;
        for (size_t t = 0; t < _tileActivation.size(); ++t)
        {
            if (!_tileActivation[t]) continue;
            if (_tilePriority[t] <= 0.0f)
            {
                ++off;
                if (_nowSeconds - _lastVisibleTime[t] > graceSeconds) ++cand;
            }
        }
        std::printf("[evict] frame=%llu active=%zu max=%zu viewproj=%d off=%zu cand=%zu hard=%d grace=%.1f\n",
                    (unsigned long long)_frameIndex, _activeInstances, _maxActive,
                    _hasViewProj ? 1 : 0, off, cand, _hardMaxActive ? 1 : 0, graceSeconds);
    }
    if (_hasViewProj && overCap)
    {
        for (size_t t = 0;
             t < _tileActivation.size() &&
             ((_maxActive > 0 && _activeInstances > _maxActive) ||
              (_activeCostCap > 0 &&
               (_activeCost > _activeCostCap || _capBlockedOnScreen))) &&
             _evictedLastUpdate < maxEvictionsPerUpdate;
             ++t)
        {
            if (!_tileActivation[t]) continue;
            if (t < _tileSelected.size() && _tileSelected[t]) continue; // user selection
            if (_tilePriority[t] > 0.0f) continue;                // on screen
            if (_nowSeconds - _lastVisibleTime[t] <= graceSeconds) continue;
            _tileActivation[t] = 0;
            _activeInstances -= _tileInstanceCount[t];
            // Subtract the cost recorded at activation: a re-sort may have
            // re-weighted _tileCost since then.
            const uint32_t evictCost =
                (t < _tileActivatedCost.size() && _tileActivatedCost[t] > 0)
                    ? _tileActivatedCost[t]
                    : ((_costWeightedBudget && t < _tileCost.size()) ? _tileCost[t]
                                                                    : _tileInstanceCount[t]);
            if (t < _tileActivatedCost.size()) _tileActivatedCost[t] = 0;
            _activeCost = (_activeCost > evictCost) ? (_activeCost - evictCost) : 0;
            --_activeTiles;
            if (t < _tileResidency.size() && _tileResidency[t] == 2 && _residentTiles > 0) --_residentTiles;
            if (t < _tileResidency.size()) _tileResidency[t] = 3; // Evictable
            ++_evictedLastUpdate;
            ++_evictedTotal;
        }
        // Hard cap, or the frame-budget policy when the cost cap has been
        // lowered below the active set: if evicting every off-screen tile was
        // not enough, drop the lowest-priority on-screen tiles too (controlled
        // pop, tail of the priority order first). Each eviction arms a
        // reactivation cooldown so the strict cap cannot degenerate into a
        // per-frame evict/activate churn.
        const bool capNeedsVisibleEviction = _capEvictVisible && _activeCostCap > 0 &&
            _activeCost > _activeCostCap;
        if (((_hardMaxActive && _maxActive > 0) || capNeedsVisibleEviction) &&
            _evictCooldown.size() == _tileActivation.size())
        {
            for (size_t k = _tileOrder.size();
                 k-- > 0 && _evictedLastUpdate < maxEvictionsPerUpdate;)
            {
                if (_activeInstances <= _maxActive &&
                    !(_activeCostCap > 0 && _activeCost > _activeCostCap))
                    break;
                const uint32_t t = _tileOrder[k];
                if (!_tileActivation[t]) continue;
                if (t < _tileSelected.size() && _tileSelected[t]) continue; // user selection
                if (_evictCooldown[t] > 0) continue;
                _tileActivation[t] = 0;
                _activeInstances -= _tileInstanceCount[t];
                const uint32_t evictCost =
                    (t < _tileActivatedCost.size() && _tileActivatedCost[t] > 0)
                        ? _tileActivatedCost[t]
                        : ((_costWeightedBudget && t < _tileCost.size()) ? _tileCost[t]
                                                                        : _tileInstanceCount[t]);
                if (t < _tileActivatedCost.size()) _tileActivatedCost[t] = 0;
                _activeCost = (_activeCost > evictCost) ? (_activeCost - evictCost) : 0;
                --_activeTiles;
                if (t < _tileResidency.size() && _tileResidency[t] == 2 && _residentTiles > 0) --_residentTiles;
                if (t < _tileResidency.size()) _tileResidency[t] = 3; // Evictable
                if (_evictCooldownFrames > 0)
                {
                    if (_evictCooldown[t] == 0) ++_evictCooldownPending;
                    _evictCooldown[t] = _evictCooldownFrames;
                }
                ++_evictedLastUpdate;
                ++_evictedTotal;
            }
        }
        // Recompute resident count defensively (cheap O(T) only when over cap).
        _residentTiles = 0; _prefetchedTiles = 0;
        _offScreenActive = 0;
        for (size_t t = 0; t < _tileResidency.size(); ++t) {
            if (_tileActivation[t]) { _tileResidency[t] = 2; ++_residentTiles; 
                if (_capBlockedOnScreen && _hasViewProj && _tilePriority[t] <= 0.0f) ++_offScreenActive; }
            else if (_tileResidency[t] == 1) ++_prefetchedTiles;
            else if (_tileResidency[t] != 3) _tileResidency[t] = 0;
        }
    }

    // Residency state machine diagnostics (FVM_RESIDENCY_DEBUG=1): recount
    // from the state array and print tracked vs actual. Drift means a
    // transition updated the state without its counter (or vice versa).
    static const bool residencyDebug = std::getenv("FVM_RESIDENCY_DEBUG") != nullptr;
    if (residencyDebug && (_frameIndex % 60) == 0)
    {
        size_t un = 0, pre = 0, res = 0, ev = 0;
        for (uint8_t st : _tileResidency)
        {
            switch (st)
            {
            case 1: ++pre; break;
            case 2: ++res; break;
            case 3: ++ev; break;
            default: ++un; break;
            }
        }
        std::printf("[residency] frame=%llu tiles=%zu unloaded=%zu prefetched=%zu/%zu resident=%zu/%zu evictable=%zu\n",
                    (unsigned long long)_frameIndex, _tileResidency.size(), un,
                    _prefetchedTiles, pre, _residentTiles, res, ev);
    }
    return _tileActivation;
}
} // namespace gpu

