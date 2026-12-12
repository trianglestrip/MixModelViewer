// Progressive tile activation. Split out of pipeline.h so the scheduler
// (750 lines, depends only on fvm::Model) does not live in the render
// pipeline header; see the class comment for the full design notes.
#pragma once

#include "fvm_format.h"

#include <algorithm>
#include <cstdint>
#include <vector>

namespace gpu {

// Progressive tile activation with a per-frame budget, nearest-to-eye first
// (roadmap 4.2, round 7): tiles closest to the eye activate first, so a
// frame budget produces a useful image immediately. The order re-sorts when
// the eye moves beyond 5% of the scene diagonal; already-activated tiles
// stay active (activation is monotonic) and only future budget allocations
// follow the view.
//
// Progressive tile activation with a Navisworks-aligned interaction model:
// the activation mask is monotonic and update() ALWAYS returns the full
// active set - geometry never disappears, from any viewpoint, while the
// user navigates. Responsiveness during interaction is achieved by
// throttling the streaming budget (how many NEW instances join per frame),
// not by hiding already-activated geometry; see the frame loop in the
// viewer for the AIMD controller that steers that budget.
class ProgressiveScheduler
{
public:
    ProgressiveScheduler(const fvm::Model& model, size_t budget = 4096);

    // Streaming budget for this frame, in INSTANCE-equivalents (the unit the
    // BudgetController's AIMD window is tuned in). The activation walk charges
    // cost when cost-weighted budgeting is on, so the value is converted to
    // cost units here - the single place where the two units meet - and the
    // sustained cost cap and the per-frame budget always share one unit.
    void setBudget(size_t instances)
    {
        _budgetInstances = instances;
        const size_t instanceCount = _model.instanceCount();
        const size_t avgCost = instanceCount > 0
            ? std::max<size_t>(1, _totalCost / instanceCount) : 1;
        _budget = _costWeightedBudget ? instances * avgCost : instances;
    }
    size_t budgetInstances() const { return _budgetInstances; }

    // Working-set cap (0 = unlimited). Once the active instance count exceeds
    // the cap, tiles that are outside the frustum and have not been visible
    // for a grace period are deactivated, oldest first. Eviction only touches
    // off-screen tiles, so nothing pops; turning back re-streams them.
    void setMaxActive(size_t maxActive) { _maxActive = maxActive; }
    void setEvictGraceSeconds(double s) { _evictGraceSeconds = s; }
    // Hard cap mode: when over cap, evict off-frustum tiles immediately (no
    // 3s grace) and, if that is not enough, evict the lowest-priority
    // on-screen tiles too (controlled pop) so the cap is strict under camera
    // motion. Evicted tiles get a reactivation cooldown (`setEvictCooldownFrames`)
    // so the hard cap cannot turn into per-frame evict/activate churn.
    void setHardMaxActive(bool enabled) { _hardMaxActive = enabled; }
    bool hardMaxActive() const { return _hardMaxActive; }
    void setEvictCooldownFrames(uint32_t frames) { _evictCooldownFrames = frames; }
    uint32_t evictCooldownFrames() const { return _evictCooldownFrames; }
    // Frame-budget policy: when the sustained cost cap falls below the active
    // set, drop the lowest-priority ON-SCREEN tiles too (controlled pop) so the
    // frame target can be recovered on models whose whole extent is visible.
    // Off = protect visible tiles and only freeze the cap (old behaviour).
    void setCapEvictVisible(bool enabled) { _capEvictVisible = enabled; }
    bool capEvictVisible() const { return _capEvictVisible; }
    // Request culling while moving (Cesium cullRequestsWhileMoving): a tile
    // whose world size is small compared to the camera's per-update movement
    // is likely off-screen by the time its data arrives, so it is skipped
    // until the motion slows. Nothing is dropped - idle backfill activates it.
    void setCullWhileMoving(bool enabled) { _cullWhileMoving = enabled; }
    bool cullWhileMoving() const { return _cullWhileMoving; }
    void setCullMovingMultiplier(float m) { _cullMovingMult = std::max(0.0f, m); }
    float cullMovingMultiplier() const { return _cullMovingMult; }
    // Inactive on-screen tiles skipped by the moving-cull in the last update.
    size_t movingCulledTiles() const { return _movingCulled; }
    // Prefetch quality: tiles that were prefetched and then activated while
    // still resident (a hit). Velocity-predicted prefetch should raise this.
    size_t prefetchHits() const { return _prefetchHits; }
    size_t evictedTilesLastUpdate() const { return _evictedLastUpdate; }
    size_t evictedTilesTotal() const { return _evictedTotal; }

    // Screen-center secondary key (default on). The primary key is the
    // projected AABB area, quantized into log-area buckets; within one bucket
    // the tile whose projected center is closer to the screen center wins.
    // This mirrors the foveated priority digit in CesiumJS 3D Tiles
    // (Cesium3DTile::updatePriority / isPriorityDeferred). Off = pure area
    // order from before this change.
    void setCenterPriority(bool enabled) { _centerPriority = enabled; }
    bool centerPriority() const { return _centerPriority; }
    // Selection-aware scheduling: tiles that contain selected instances are
    // activated before the priority walk (same budget and cap rules), so a
    // selected subtree stays visible under a tight working-set cap instead of
    // waiting behind higher-priority geometry. Empty list = off.
    void setSelectedTiles(std::vector<uint32_t> tiles)
    {
        _selectedTiles = std::move(tiles);
        // Membership flag for the reclaim pass: selected tiles are protected
        // from eviction (same idea as the Cesium selection priority digit).
        uint32_t maxTile = 0;
        for (uint32_t t : _selectedTiles) maxTile = std::max(maxTile, t);
        _tileSelected.assign(_selectedTiles.empty() ? 0 : maxTile + 1, 0);
        for (uint32_t t : _selectedTiles) _tileSelected[t] = 1;
    }
    // Enable the selected-first pre-pass (the list can still be set while this
    // is off - the active counter is then the plain-walk reference value).
    void setSelectPriority(bool enabled) { _selectPriority = enabled; }
    bool selectPriority() const { return _selectPriority; }
    size_t selectedTilesActive() const { return _selectedActive; }
    size_t selectedTilesCount() const { return _selectedTiles.size(); }

    // Center coverage: share of the projected on-screen area that is active,
    // restricted to tiles whose projected center lies inside the central
    // fraction (default 0.5 -> the middle half of the screen). Active area is
    // weighted by the same projected-AABB area the priority order uses.
    // 0 when no view is set. Compared between --center-priority on/off.
    void setCenterCoverageRadius(float fraction) { _centerCoverageFrac = std::clamp(fraction, 0.05f, 1.0f); }
    float centerCoverage() const { return _centerCoverage; }
    float centerVisibleArea() const { return _centerVisibleArea; }
    float centerActiveArea() const { return _centerActiveArea; }

    // Screen-space priority input. With the exact view-projection matrix and
    // viewport, a tile's priority is the area its AABB covers in pixels, and
    // the frustum derived from the same matrix supplies the V term of
    // NAVISWORKS_PIPELINE 4.1 (P = f(D, A, V)): tiles completely outside the
    // frustum are culled outright instead of consuming streaming budget.
    void setViewProjection(const float viewProj[16], int viewportWidth, int viewportHeight);

    // false while the user navigates: only on-screen tiles may consume the
    // frame budget ("objects completely outside the frustum are culled
    // outright"). true once the camera is idle: the remaining tiles stream in
    // priority order to backfill the model (section 3, "camera stops, fill in
    // the missing detail"). Activation stays monotonic either way.
    void setBackfill(bool enabled) { _backfill = enabled; }

    // Ordering hint from the GPU tile-visibility readback (PARITY_ROADMAP
    // 8.2 P0, round 26). mask[t] == 0 defers tile t to the second budget
    // pass; it is never skipped, so backfill always completes the whole
    // model. A null or empty mask clears the hint. The scheduler copies the
    // data, so the caller may reuse its buffer; entries beyond the mask
    // default to visible (never defer a tile without information).
    void setTileOcclusionMask(const std::vector<uint8_t>* mask);
    // Pixel-coverage hint (visible proxy boxes 0..8 per tile from the Hi-Z
    // test). The priority area is scaled by 0.25 + 0.75 * coverage/8, so a
    // tile that is 7/8 hidden stops outranking a fully visible one of similar
    // size. Null/empty clears the hint (coverage 1).
    void setTileCoverage(const std::vector<uint8_t>* coverage);
    // Post-cull drawn instance count per tile (the exact coverage signal, vs
    // the proxy-box approximation). Only active tiles have counts; inactive
    // ones read 0 and are uniformly weighted, so the order among activation
    // candidates is unchanged.
    void setTileDrawn(const std::vector<uint32_t>* drawn);
    // true = weight the priority by drawn/total instead of proxy boxes.
    void setCoverageFromDrawn(bool enabled) { _coverageFromDrawn = enabled; }
    bool coverageFromDrawn() const { return _coverageFromDrawn; }
    // Whether the coverage hint weights the priority (default on).
    void setCoveragePriority(bool enabled) { _coveragePriority = enabled; }
    bool coveragePriority() const { return _coveragePriority; }
    // Active share of the coverage-weighted projected area over all visible
    // tiles (0..1): the A/B metric for the coverage hint.
    float coverageActive() const { return _coverageActive; }
    // Hierarchical activation (opt-in): tiles are grouped into cells of 64
    // consecutive (spatially coherent) ids; cell boxes are projected first and
    // only the tiles of visited cells get their priority computed. Tiles past
    // the budget keep their previous priority.
    void setHierarchicalActivation(bool enabled) { _hierActivation = enabled; }
    bool hierarchicalActivation() const { return _hierActivation; }
    size_t cellsVisited() const { return _cellsVisited; }
    // IO-pending hint from the renderer: a non-zero entry means the tile's
    // instance chunks are not resident, so activating it costs an upload.
    // The cost model adds a penalty for those tiles (cost-weighted mode).
    // Null or empty clears the hint. Copied; entries beyond the mask are
    // treated as resident (no penalty without evidence).
    void setTileIoPending(const std::vector<uint8_t>* pending);
    size_t ioPendingTiles() const { return _ioPendingTiles; }
    // Occlusion rescue (2-phase HZB scheduling, optional): a tile that stays in
    // the deferred set (mask==0 and not active) for more than `frames`
    // consecutive update() calls is promoted to the visible-first pass, so a
    // stale mask (Hi-Z is skipped while the camera moves) can never starve it.
    // 0 = off: the mask only reorders within the current frame (default).
    void setOcclusionRescueFrames(uint32_t frames) { _occlusionRescueFrames = frames; }
    uint32_t occlusionRescueFrames() const { return _occlusionRescueFrames; }
    // Not-yet-active tiles currently carrying mask==0: the deferred backlog
    // the second pass still has to activate. 0 when no hint is set.
    size_t occludedDeferredTiles() const { return _occludedDeferred; }
    // 2-phase HZB scheduling: tiles rejected by stale HZB are kept as
    // candidates and rescued (promoted to pass 1) when a fresh pyramid marks
    // them visible. Candidate count is telemetry.
    size_t occlusionCandidateTiles() const { return _occlusionCandidates; }
    // Cost-weighted budget: consume budget by estimated render cost
    // (triangle-weighted) instead of raw instance count.
    void setCostWeightedBudget(bool enabled) { _costWeightedBudget = enabled; }
    bool costWeightedBudget() const { return _costWeightedBudget; }
    // Minimum updates between two re-sorts during motion (default 2). The
    // viewer raises it while the GPU frame cost is above the target
    // deadzone, trading a little ordering staleness for less CPU work.
    void setResortMinFrames(uint32_t frames) { _resortMinFrames = frames > 0 ? frames : 1; }
    uint32_t resortMinFrames() const { return _resortMinFrames; }
    // Sustained active-set cost cap (0 = unlimited). Unlike the per-frame
    // streaming budget, this bounds how much geometry may stay active at
    // once: the scheduler stops activating new tiles when the cap would be
    // exceeded, so an over-budget scene stays progressive instead of
    // dropping below the target frame rate. Units match _tileCost
    // (instance-equivalent); the viewer derives the cap from the measured
    // GPU draw time.
    void setActiveCostCap(size_t cap) { _activeCostCap = cap; }
    size_t activeCostCap() const { return _activeCostCap; }
    size_t activeCost() const { return _activeCost; }
    size_t totalCost() const { return _totalCost; }
    enum class Residency : uint8_t { Unloaded = 0, Prefetched = 1, Resident = 2, Evictable = 3 };
    Residency tileResidency(uint32_t tile) const {
        return tile < _tileResidency.size() ? static_cast<Residency>(_tileResidency[tile]) : Residency::Unloaded;
    }
    size_t residentTileCount() const { return _residentTiles; }
    size_t prefetchedTileCount() const { return _prefetchedTiles; }

    const std::vector<uint8_t>& update(const float eye[3]);
    size_t activeInstanceCount() const { return _activeInstances; }
    size_t activeTileCount() const { return _activeTiles; }
    bool complete() const { return _activeInstances >= _model.instanceCount(); }
    // Last update was cap-blocked on a tile that is on screen (see the
    // reclaim pass in update()). Used by the --cap-rotate-test probe.
    bool capBlockedOnScreen() const { return _capBlockedOnScreen; }
    // Active tiles that are currently outside the frustum (evictable when the
    // cap blocks a visible tile). Computed only on such frames.
    size_t offScreenActiveTiles() const { return _offScreenActive; }
    // Per-tile screen priority from the last re-sort (0 = outside the
    // frustum). Shared with the renderer so instance chunk loading can follow
    // the same order the scheduler used to pick tiles.
    const std::vector<float>& tilePriorities() const { return _tilePriority; }
    // Current priority order (highest first): the residency manager walks it
    // instead of re-sorting the active set.
    const std::vector<uint32_t>& tileOrder() const { return _tileOrder; }

private:
    const fvm::Model& _model;
    size_t _budget;
    // Last budget in instance-equivalents, before the cost conversion.
    size_t _budgetInstances = 0;
    size_t _activeInstances = 0;
    size_t _activeTiles = 0;
    size_t _maxActive = 0;
    double _evictGraceSeconds = 3.0;
    size_t _evictedLastUpdate = 0;
    size_t _evictedTotal = 0;
    bool _hardMaxActive = false;
    // Frames a hard-cap eviction keeps a tile out before it may reactivate.
    uint32_t _evictCooldownFrames = 30;
    bool _capEvictVisible = true;
    bool _cullWhileMoving = false;
    float _cullMovingMult = 1.0f;
    size_t _movingCulled = 0;
    float _prevFrameEye[3] = {0.0f, 0.0f, 0.0f};
    bool _prevFrameEyeValid = false;
    size_t _prefetchHits = 0;
    bool _centerPriority = true;
    // Quantized sort keys (precomputed per re-sort): primary = log2(area)
    // bucket (8/octave), secondary = screen-center factor bucket. The center
    // key only breaks near-equal areas - measurements on S1 showed no
    // steady-state coverage change, but it costs one integer compare and
    // matches the foveated ordering semantics of CesiumJS 3D Tiles.
    std::vector<uint32_t> _sortBucketArea;
    std::vector<uint32_t> _sortBucketCenter;
    std::vector<uint32_t> _visibleTileScratch; // frustum-restricted re-sort
    bool _hierActivation = false;
    size_t _cellsVisited = 0;
    // Cell grouping (64 consecutive tiles): union AABB + instance sum.
    size_t _cellCount = 0;
    std::vector<float> _cellCenter;   // 3 per cell
    std::vector<float> _cellHalf;     // 3 per cell
    std::vector<float> _cellPriority;
    std::vector<uint32_t> _cellOrder;
    std::vector<uint32_t> _cellInstances;
    // Highest member-tile priority measured the last time the cell was
    // visited, and whether it was ever visited. Cells are ordered by this
    // (observed content) instead of the cell-box area once known, which keeps
    // the walk's order close to the true tile order.
    std::vector<float> _cellMemberMax;
    std::vector<uint8_t> _cellSeen;
    // Best-first merge across cells: every cell's members sorted descending,
    // a cursor per cell and a max-heap keyed by the best pending entry (the
    // box-area bound until the cell is refined, then the true member priority).
    std::vector<uint32_t> _cellMembers;
    std::vector<uint32_t> _cellCursor;
    std::vector<uint8_t> _cellRefined;
    std::vector<std::pair<float, uint32_t>> _cellHeap;
    std::vector<uint8_t> _visitedScratch; // hierarchical walk bookkeeping
    // 1 = the tile's priority was recomputed in the current re-sort. Stale
    // tiles (hierarchical tail) must not stop the activation walk.
    std::vector<uint8_t> _tileFresh;
    std::vector<float> _tileRawArea; // projected AABB area before the coverage weight
    std::vector<uint8_t> _tileCoverage;
    bool _hasTileCoverage = false;
    bool _coveragePriority = true;
    bool _coverageFromDrawn = false;
    std::vector<uint32_t> _tileDrawnCounts;
    float _coverageActive = 0.0f;
    std::vector<uint32_t> _selectedTiles;
    bool _selectPriority = true;
    std::vector<uint8_t> _tileSelected;
    size_t _selectedActive = 0;
    float _centerCoverageFrac = 0.5f;
    float _centerCoverage = 0.0f;
    float _centerVisibleArea = 0.0f;
    float _centerActiveArea = 0.0f;
    std::vector<uint32_t> _evictCooldown;
    bool _costWeightedBudget = false;
    size_t _activeCost = 0;
    size_t _activeCostCap = 0;
    size_t _totalCost = 0;
    uint64_t _frameIndex = 0;
    // Wall-clock time (seconds) each tile was last inside the frustum. Time,
    // not frame count: a 10M scene runs at ~14 fps, so a frame-based grace
    // period silently stretched to 13 s.
    std::vector<double> _lastVisibleTime;
    double _nowSeconds = 0.0;
    // Monotonic progressive state; update() returns it in full.
    std::vector<uint8_t> _tileActivation;
    std::vector<uint32_t> _tileOrder;
    std::vector<uint32_t> _tileInstanceCount;
    // Per-bucket center + half-extent (3 floats each) for priority sorting.
    // Tile-record AABBs when the file has a tile table; bucket centroids
    // (half 0) for legacy index-bucket files.
    std::vector<float> _tileCenter;
    std::vector<float> _tileHalf;
    // Per-bucket AABB half-diagonal: the "A" term of the Navisworks priority
    // P = f(D, A, V) - half-diagonal over clamped eye distance approximates
    // the on-screen angular size that steers the streaming budget.
    std::vector<float> _tileHalfDiag;
    // Per-tile projected AABB area in pixels, recomputed on every re-sort.
    // 0 means "outside the frustum": skipped while navigating, streamed only
    // when backfilling. This is the priority the budget follows - the user
    // sees pixels, so the tile covering the most pixels loads first.
    std::vector<float> _tilePriority;
    // Precomputed sort keys for one re-sort: the comparator must stay cheap
    // (O(T log T) calls), so per-tile math (eye distance, angular size) is
    // done once in O(T) instead of inside every comparison.
    std::vector<float> _sortKeyA; // primary: projected area (or 0 without view)
    std::vector<float> _sortKeyB; // secondary: angular size, or -distance^2
    std::vector<float> _sortKeyC; // foveation: 1 = screen center, 0 = edge/behind
    // Ordering-only occlusion hint (PARITY_ROADMAP 8.2 P0, round 26): one
    // byte per bucket, straight from the Hi-Z tileVisible readback. The
    // budget walk runs two passes - mask!=0 first, mask==0 second - so the
    // hint reorders, never drops. Occlusion masks flip abruptly from frame
    // to frame; hard-gating candidates on them starves the region the user
    // turns to next (Cesium semantics: stop refinement, not cull).
    std::vector<uint8_t> _tileOcclusionMask;
    bool _hasOcclusionMask = false;
    size_t _occludedDeferred = 0;
    size_t _occlusionCandidates = 0;
    // Consecutive updates each tile has spent deferred (mask==0, inactive).
    // Bounded by _occlusionRescueFrames when rescue is enabled.
    uint32_t _occlusionRescueFrames = 0;
    std::vector<uint32_t> _tileDeferAge;
    // IO-pending mask (1 = instance chunks not resident) and its live count.
    std::vector<uint8_t> _tileIoPending;
    bool _hasTileIoPending = false;
    size_t _ioPendingTiles = 0;
    // Number of tiles with a non-zero eviction cooldown, so the per-update
    // decrement can be skipped entirely when nothing is cooling down.
    size_t _evictCooldownPending = 0;
    // Prefetch cadence: PrefetchVirtualMemory is a syscall and touched pages
    // are resident after the first call, so re-issue at most every N updates.
    uint32_t _prefetchCountdown = 0;
    // Per-tile estimated render cost (triangle-weighted units). Used when
    // cost-weighted budget is enabled; falls back to instance count.
    // _tileBaseCost is the view-independent part (triangles + instances);
    // _tileCost is the effective cost, adding a screen-coverage term after a
    // re-sort (fragment work grows with projected pixels). Eviction subtracts
    // _tileActivatedCost, the value recorded when the tile was activated, so
    // a later re-weight never corrupts the running _activeCost.
    std::vector<uint32_t> _tileCost;
    std::vector<uint32_t> _tileBaseCost;
    std::vector<uint32_t> _tileActivatedCost;
    // Residency state machine per tile (Unloaded/Prefetched/Resident/Evictable).
    std::vector<uint8_t> _tileResidency;
    size_t _residentTiles = 0;
    size_t _prefetchedTiles = 0;
    float _viewProj[16] = {};
    float _frustum[24] = {}; // 6 planes, Gribb-Hartmann, normalized
    int _viewportW = 0;
    int _viewportH = 0;
    bool _hasViewProj = false;
    bool _hasFrustum = false;
    bool _backfill = true;
    float _lastEye[3] = {0, 0, 0};
    float _resortRadiusSq = 0.0f;
    bool _orderValid = false;
    // Frame of the last re-sort: during continuous motion the eye moves past
    // the radius threshold every frame, so cap the O(T log T) sort to every
    // other update. One frame of ordering staleness is harmless (activation
    // is monotonic and the walk restarts from the top every frame).
    uint64_t _lastResortFrame = 0;
    uint32_t _resortMinFrames = 2;
    bool _capBlockedOnScreen = false;
    size_t _offScreenActive = 0;
};
} // namespace gpu

