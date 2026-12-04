#pragma once

#include "fvm_format.h"
#include "gl_core.h"
#include "gpu_resources.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace gpu {

struct FrameStats
{
    uint64_t totalInstances = 0;
    uint64_t submittedInstances = 0;
    uint64_t activeTiles = 0;
    uint32_t drawCalls = 0;
    float cullMs = 0.0f;
    float drawMs = 0.0f;
    float resetMs = 0.0f;
    // GPU-side duration of the reset + cull dispatches, measured with a
    // GL_TIME_ELAPSED query ring (see pollGpuCullMs). The CPU-side cullMs is
    // only the submission cost; the GPU time is what the two-phase tile cull
    // actually saves.
    double gpuCullMsSum = 0.0;
    uint32_t gpuCullSamples = 0;
    // Inner measurement of the phase-2 (instance) dispatch only, used to
    // attribute the cull cost between the tile pass and the instance pass.
    double gpuInstanceCullMsSum = 0.0;
    uint32_t gpuInstanceCullSamples = 0;
    bool readbackValid = false;

    double avgGpuCullMs() const
    {
        return gpuCullSamples ? gpuCullMsSum / gpuCullSamples : 0.0;
    }
    double avgGpuInstanceCullMs() const
    {
        return gpuInstanceCullSamples ? gpuInstanceCullMsSum / gpuInstanceCullSamples : 0.0;
    }
};

// R32UI + depth render target for instance-id picking.
//
// The target is 1x1: instead of rasterizing the whole scene into a full-size
// id buffer and reading one pixel back, the pick pass renders into a single
// texel. The projection matrix is skewed so that only the pixel under the
// cursor survives the frustum test, which turns a 1280x720 pass into a 1x1
// pass without any change to the vertex or fragment shaders.
class PickTarget
{
public:
    PickTarget() = default;
    ~PickTarget() = default;

    bool initialize(osg::GLExtensions* g, int width, int height, std::string* error);
    void bind(osg::GLExtensions* g);
    void unbind(osg::GLExtensions* g);
    uint32_t read(osg::GLExtensions* g);
    // Depth [0,1] at the pick texel (GL_DEPTH_COMPONENT24 attachment), used
    // to unproject the picked point to world space. 1.0 = background.
    float readDepth(osg::GLExtensions* g);
    void destroy(osg::GLExtensions* g);
    // Window size, used to derive the pick projection.
    int width() const { return _width; }
    int height() const { return _height; }
    // Render target size (always 1x1 for the 1x1 pick).
    int fboWidth() const { return _fboWidth; }
    int fboHeight() const { return _fboHeight; }

private:
    unsigned int _fbo = 0;
    unsigned int _color = 0;
    unsigned int _depth = 0;
    int _width = 0;
    int _height = 0;
    int _fboWidth = 1;
    int _fboHeight = 1;
};

class Pipeline
{
public:
    explicit Pipeline(const fvm::Model& model);
    ~Pipeline();

    bool initialize(osg::GLExtensions* g, std::string* error);
    void release(osg::GLExtensions* g);

    // Compile the model-independent shader programs once, before any model
    // is loaded. Calling this from empty-start avoids a ~27 ms compile stall
    // on the first HUD click. Safe to call multiple times (idempotent).
    static bool warmupShaders(osg::GLExtensions* g, std::string* error);

    // Main visible pass. Assumes the default framebuffer is bound and cleared.
    // PBR shading: GGX specular + ACES tone mapping in the fragment shader.
    struct PbrStyle
    {
        float roughness = 0.45f;   // 0 = mirror, 1 = fully diffuse
        float metalness = 0.05f;   // 0 = dielectric, 1 = metallic
    };
    void render(osg::GLExtensions* g, const float viewProj[16],
                const float frustum[24], const float cameraPos[3],
                const std::vector<uint8_t>& tileActivation,
                uint32_t selectedId = 0xffffffffu,
                const PbrStyle& pbr = {});

    // Offscreen pass; writes instanceId+1 into the R32UI target (0 = miss).
    // The target is 1x1, so pickX/pickY select the pixel under the cursor
    // through a skewed projection matrix instead of a full-size id buffer.
    void renderPick(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const float cameraPos[3],
                    const std::vector<uint8_t>& tileActivation,
                    PickTarget* target, int pickX, int pickY);

    const FrameStats& stats() const { return _stats; }
    const UploadedBuffers& buffers() const { return _buffers; }
    void setFrustumCulling(bool enabled) { _frustumCulling = enabled; }

    // CPU-computed tile visibility mask (frustum + software occlusion, see
    // OcclusionCuller). When set before render()/renderPick(), cull()
    // uploads it into tileVisibleSsbo and skips the GPU tile dispatch; the
    // instance pass then gates on the CPU mask exactly as it would on the
    // GPU phase-1 output. The mask is consumed by the next cull and cleared.
    void setExternalTileMask(std::vector<uint32_t> mask);

    // Read back the per-geometry visible counts. stalls the pipeline; use
    // for validation/benchmark only, never in the interactive frame loop.
    uint64_t readVisibleCount(osg::GLExtensions* g);

    // Non-blocking variant: returns true and writes *out when a fresh count
    // has arrived. The counts of an older frame are read back only after
    // their fence has signalled, so the HUD never stalls the render loop.
    bool pollVisibleCount(osg::GLExtensions* g, uint64_t* out);

    // Collects finished GL_TIME_ELAPSED results for the cull region into the
    // frame stats. Probes the query ring for results the GPU has already
    // produced, so the call never blocks; call it once per frame and read
    // avgGpuCullMs() at benchmark end.
    bool pollGpuCullMs(osg::GLExtensions* g);

    // Same for the inner phase-2 (instance pass) measurement.
    bool pollInstanceCullMs(osg::GLExtensions* g);

    // Consistency check of the cull outputs of the most recent frame.
    //
    // The cull shader writes the visible count of a geometry and the matching
    // draw command independently, so the two must agree. A mismatch means the
    // per-frame reset did not clear the previous frame's instance count, and
    // the draw would read past the end of the compact list. The check also
    // verifies that no geometry reports more instances than it has slots.
    // Returns false and fills *error on the first violation.
    bool validateVisibleCounts(osg::GLExtensions* g, std::string* error,
                                uint64_t* visibleTotal = nullptr,
                                uint64_t* submittedTotal = nullptr);

    void setVisible(uint32_t instanceId, bool visible, osg::GLExtensions* g);

private:
    // Shader programs are model-independent: compiling them is ~27 ms and
    // doing it on every HUD model switch froze the frame loop. They are
    // compiled once per process and shared by all Pipeline instances; the
    // uniform locations below are resolved once alongside them. release()
    // deliberately leaves the shared programs alive.
    struct SharedPrograms
    {
        unsigned int reset = 0, tileCull = 0, cull = 0, draw = 0, pick = 0;
        int uViewProjCull = -1, uFrustum = -1, uDisableFrustum = -1;
        int uFrustumTile = -1, uDisableFrustumTile = -1;
        int uHasTiles = -1, uAllVisible = -1, uGroupsPerTile = -1;
        int uTileCount = -1, uTileSize = -1, uInstanceCount = -1;
        int uActiveTiles = -1;
        int uViewProjDraw = -1, uViewProjPick = -1, uCameraPos = -1, uSelectedId = -1;
        int uHasColors = -1, uHasColorsPick = -1;
        int uRoughness = -1, uMetalness = -1;
        bool ready = false;
    };
    static SharedPrograms& sharedPrograms();
    static bool compileSharedPrograms(osg::GLExtensions* g, std::string* error);

    // Resets the cull outputs of one ring slot on the GPU.
    void resetSlot(osg::GLExtensions* g, unsigned int countBuffer, unsigned int commandBuffer);

    // Two-phase cull: phase 1 tests the tile AABBs against the frustum and
    // writes tileVisible; phase 2 runs one workgroup per tile and skips the
    // tiles phase 1 rejected. Files without a tile table fall back to the
    // thread-per-instance dispatch inside the same shader.
    void cull(osg::GLExtensions* g, const float viewProj[16],
              const float frustum[24], const std::vector<uint8_t>& tileActivation,
              unsigned int countBuffer, unsigned int commandBuffer);

    const fvm::Model& _model;
    UploadedBuffers _buffers;
    unsigned int _resetProgram = 0;
    unsigned int _tileCullProgram = 0;
    unsigned int _cullProgram = 0;
    unsigned int _drawProgram = 0;
    unsigned int _pickProgram = 0;
    int _uViewProjCull = -1;
    int _uFrustum = -1;
    int _uDisableFrustum = -1;
    int _uFrustumTile = -1;
    int _uDisableFrustumTile = -1;
    int _uHasTiles = -1;
    int _uAllVisible = -1;
    int _uGroupsPerTile = -1;
    int _uTileCount = -1;
    int _uTileSize = -1;
    int _uInstanceCount = -1;
    // Union of the tile AABBs (world space). When this box is entirely
    // inside the frustum, every tile would pass the tile pass, so it is
    // skipped and phase 2 runs ungated (uAllVisible).
    float _sceneMin[3] = {0, 0, 0};
    float _sceneMax[3] = {0, 0, 0};
    bool _sceneBoxValid = false;
    int _uActiveTiles = -1;
    int _uViewProjDraw = -1;
    int _uViewProjPick = -1;
    int _uCameraPos = -1;
    int _uSelectedId = -1;
    // Draw-path vertex-color gate (uHasColors). Resolved on every program
    // that links the instance vertex shader; set explicitly per frame.
    int _uHasColors = -1;
    int _uRoughness = -1;
    int _uMetalness = -1;
    int _uHasColorsPick = -1;
    FrameStats _stats;
    bool _initialized = false;
    bool _frustumCulling = true;
    std::vector<uint32_t> _externalTileMask;

    // Ring of cull outputs. Slot i holds the counts and draw commands of the
    // frame that used it, plus a fence that tells us when the GPU is done.
    int _ringSlot = 0;
    int _ringFilled = 0;
    // osg::GLsync, not the global GLsync: OSG's extension table uses its own
    // typedef, and the two are distinct types in the same translation unit.
    osg::GLsync _ringFence[UploadedBuffers::kFrameRingSlots] = {};
    std::vector<uint32_t> _ringCounts;
    // Staging buffer for the 256-entry tile activation uniform.
    std::vector<uint32_t> _tileUniform;

    // GPU timing of the cull region. A small ring of GL_TIME_ELAPSED query
    // objects; a result is only read once the GPU has passed it, so the
    // collection never stalls the frame loop.
    static constexpr int kTimerSlots = 8;
    unsigned int _timerQuery[kTimerSlots] = {};
    // Timestamp pair around the phase-2 dispatch. GL_TIME_ELAPSED queries
    // cannot nest, so the inner measurement uses GL_TIMESTAMP markers, which
    // can interleave freely with the outer elapsed query.
    unsigned int _tsA[kTimerSlots] = {};
    unsigned int _tsB[kTimerSlots] = {};
    int _timerSlot = 0;
    int _tsSlot = 0;
    bool _timerActive = false;
};

// CPU-side property lookup, keyed by instance index.
//
// The property table is flat and lives in the mapped file, so a lookup is a
// pair of pointer dereferences - no hash map is built for 310k instances.
class PropertyQuery
{
public:
    explicit PropertyQuery(const fvm::Model& model);

    bool has(uint32_t instanceId) const;
    std::string_view name(uint32_t instanceId) const;
    bool getValue(uint32_t instanceId, std::string_view key, std::string_view* out) const;
    size_t valueCount(uint32_t instanceId) const;
    fvm::PropertyStore::Value value(uint32_t instanceId, size_t index) const;

private:
    const fvm::Model& _model;
};

// Progressive tile activation with a per-frame budget, nearest-to-eye first
// (roadmap 4.2, round 7): tiles closest to the eye activate first, so a
// frame budget produces a useful image immediately. The order re-sorts when
// the eye moves beyond 5% of the scene diagonal; already-activated tiles
// stay active (activation is monotonic) and only future budget allocations
// follow the view.
//
// Interactive degradation (Navisworks feel): while the user drags, the
// rendered set can be capped below the progressive full state - update()
// then returns an eye-nearest subset of the activation mask without losing
// the monotonic full state, so releasing the mouse restores the detailed
// scene with no re-activation cost.
class ProgressiveScheduler
{
public:
    ProgressiveScheduler(const fvm::Model& model, size_t budget = 4096);

    void setBudget(size_t budget) { _budget = budget; }
    const std::vector<uint8_t>& update(const float eye[3]);
    size_t activeInstanceCount() const { return _activeInstances; }
    // Instances actually returned by the last update() (the interactive
    // subset when a cap is active, the full state otherwise).
    size_t renderedInstanceCount() const { return _renderedInstances; }
    bool complete() const { return _activeInstances >= _model.instanceCount(); }
    // 0 disables the cap; any other value renders at most that many
    // instances per frame (eye-nearest tiles first) until cleared.
    void setInteractiveCap(size_t maxInstances) { _interactiveCap = maxInstances; }

private:
    const fvm::Model& _model;
    size_t _budget;
    size_t _activeInstances = 0;
    size_t _renderedInstances = 0;
    size_t _interactiveCap = 0;
    // Monotonic progressive state; update() returns a possibly capped copy.
    std::vector<uint8_t> _tileActivation;
    std::vector<uint8_t> _renderActivation;
    std::vector<uint32_t> _tileOrder;
    std::vector<uint32_t> _tileInstanceCount;
    // Per-bucket center + half-extent (3 floats each) for eye-distance
    // sorting. Tile-record AABBs when the file has a tile table; bucket
    // centroids (half 0) for legacy index-bucket files.
    std::vector<float> _tileCenter;
    std::vector<float> _tileHalf;
    float _lastEye[3] = {0, 0, 0};
    float _resortRadiusSq = 0.0f;
    bool _orderValid = false;
    size_t _cursor = 0;
};

} // namespace gpu
