// GPU-driven culling/drawing/picking pipeline orchestration.
#pragma once

#include "fvm_format.h"
#include "gl_core.h"
#include "gpu_resources.h"

#include <cstdint>
#include <string>
#include <unordered_map>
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
    bool readbackValid = false;
};

// R32UI + depth render target for instance-id picking.
class PickTarget
{
public:
    PickTarget() = default;
    ~PickTarget() = default;

    bool initialize(osg::GLExtensions* g, int width, int height, std::string* error);
    void bind(osg::GLExtensions* g);
    void unbind(osg::GLExtensions* g);
    uint32_t read(osg::GLExtensions* g, int x, int y);
    void destroy(osg::GLExtensions* g);
    int width() const { return _width; }
    int height() const { return _height; }

private:
    unsigned int _fbo = 0;
    unsigned int _color = 0;
    unsigned int _depth = 0;
    int _width = 0;
    int _height = 0;
};

class Pipeline
{
public:
    explicit Pipeline(const fvm::Model& model);
    ~Pipeline();

    bool initialize(osg::GLExtensions* g, std::string* error);
    void release(osg::GLExtensions* g);

    // Main visible pass. Assumes the default framebuffer is bound and cleared.
    void render(osg::GLExtensions* g, const float viewProj[16],
                const float frustum[24], const float cameraPos[3],
                const std::vector<uint8_t>& tileActivation,
                uint32_t selectedId = 0xffffffffu);

    // Offscreen pass; writes instanceId+1 into the R32UI target (0 = miss).
    void renderPick(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const float cameraPos[3],
                    const std::vector<uint8_t>& tileActivation,
                    PickTarget* target);

    const FrameStats& stats() const { return _stats; }
    const UploadedBuffers& buffers() const { return _buffers; }
    void setFrustumCulling(bool enabled) { _frustumCulling = enabled; }

    // Read back the per-geometry visible counts. stalls the pipeline; use
    // for validation/benchmark only, never in the interactive frame loop.
    uint64_t readVisibleCount(osg::GLExtensions* g);

    void setVisible(uint32_t instanceId, bool visible, osg::GLExtensions* g);

private:
    void cull(osg::GLExtensions* g, const float viewProj[16],
              const float frustum[24], const std::vector<uint8_t>& tileActivation);

    const fvm::Model& _model;
    UploadedBuffers _buffers;
    unsigned int _cullProgram = 0;
    unsigned int _drawProgram = 0;
    unsigned int _pickProgram = 0;
    int _uViewProjCull = -1;
    int _uFrustum = -1;
    int _uDisableFrustum = -1;
    int _uActiveTiles = -1;
    int _uTileActivation = -1;
    int _uViewProjDraw = -1;
    int _uViewProjPick = -1;
    int _uCameraPos = -1;
    int _uSelectedId = -1;
    FrameStats _stats;
    bool _initialized = false;
    bool _frustumCulling = true;
};

// CPU-side property lookup, keyed by instance index.
class PropertyQuery
{
public:
    explicit PropertyQuery(const fvm::Model& model);

    const fvm::PropertyRecord* get(uint32_t instanceId) const;
    const std::string* getValue(uint32_t instanceId, const std::string& key) const;
    const std::string& name(uint32_t instanceId) const;

private:
    const fvm::Model& _model;
    std::unordered_map<uint32_t, uint32_t> _instanceToProperty;
    static const std::string kEmpty;
};

// Progressive tile activation with a per-frame budget.
class ProgressiveScheduler
{
public:
    ProgressiveScheduler(const fvm::Model& model, size_t budget = 4096);

    void setBudget(size_t budget) { _budget = budget; }
    const std::vector<uint8_t>& update(uint32_t cameraTileHint = 0);
    size_t activeInstanceCount() const { return _activeInstances; }
    bool complete() const { return _activeInstances >= _model.instances.size(); }

private:
    const fvm::Model& _model;
    size_t _budget;
    size_t _activeInstances = 0;
    std::vector<uint8_t> _tileActivation;
    std::vector<uint32_t> _tileOrder;
    std::vector<uint32_t> _tileInstanceCount;
    size_t _cursor = 0;
    bool _sorted = false;
};

} // namespace gpu
