#pragma once

#include "fvm_format.h"
#include "gl_core.h"
#include "gpu_resources.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// Display modes (roadmap P1). Orthogonal to the optimization switches:
// Shaded is the default PBR path, Wireframe rasterizes the triangle pass as
// lines, Mono keeps lighting but replaces the per-instance albedo with a
// neutral grey (Navisworks' "monochrome" review look). Feature edges are a
// separate switch (Pipeline::setEdgesEnabled) that overlays any mode.
namespace gpu{

enum class DisplayMode
{
    Shaded = 0,
    Wireframe = 1,
    Mono = 2
};

struct FrameStats
{
    uint32_t drawCalls = 0;
    float cullMs = 0.0f;
    float drawMs = 0.0f;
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
    // GPU-side duration of the draw pass (multi-draw indirect). This is the
    // number the adaptive budget controller targets: frame time with present
    // blocking is useless on Windows, the draw query is not.
    double gpuDrawMsSum = 0.0;
    uint32_t gpuDrawSamples = 0;
    // Most recent completed sample: the controller needs the current cost,
    // not a lifetime average that lags behind a budget change.
    double lastGpuDrawMs = 0.0;
    // Same for the cull region. The budget controller sums this with
    // lastGpuDrawMs so a cull regression is not mistaken for draw headroom.
    double lastGpuCullMs = 0.0;
    // Hi-Z frames: pyramid used vs skipped because the camera moved.
    uint32_t hizUsedFrames = 0;
    uint32_t hizSkippedFrames = 0;
    // Interaction LOD proxy: instance count routed to the proxy list by the
    // most recent completed cull pass, and the peak over the run so far.
    // Read back through the same fence-gated ring as the visible counts.
    uint64_t lastProxyCount = 0;
    uint64_t proxyCountMax = 0;

    double avgGpuCullMs() const
    {
        return gpuCullSamples ? gpuCullMsSum / gpuCullSamples : 0.0;
    }
    double avgGpuDrawMs() const
    {
        return gpuDrawSamples ? gpuDrawMsSum / gpuDrawSamples : 0.0;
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
                int width, int height,
                const PbrStyle& pbr = {});

    // Offscreen pass; writes instanceId+1 into the R32UI target (0 = miss).
    // The target is 1x1, so pickX/pickY select the pixel under the cursor
    // through a skewed projection matrix instead of a full-size id buffer.
    void renderPick(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const float cameraPos[3],
                    const std::vector<uint8_t>& tileActivation,
                    PickTarget* target, float ndcX, float ndcY);

    const FrameStats& stats() const { return _stats; }
    const UploadedBuffers& buffers() const { return _buffers; }
    void setFrustumCulling(bool enabled) { _frustumCulling = enabled; }

    // Read back the per-geometry visible counts. stalls the pipeline; use
    // for validation/benchmark only, never in the interactive frame loop.
    uint64_t readVisibleCount(osg::GLExtensions* g);

    // Non-blocking variant: returns true and writes *out when a fresh count
    // has arrived. The counts of an older frame are read back only after
    // their fence has signalled, so the HUD never stalls the render loop.
    bool pollVisibleCount(osg::GLExtensions* g, uint64_t* out);

    // Per-geometry visible instance counts from the most recent successful
    // poll. Same data pollVisibleCount sums, but kept per geometry so the HUD
    // can turn instance counts into vertices/triangles actually submitted.
    // Empty until the first fence has signalled.
    const std::vector<uint32_t>& lastVisibleCounts() const { return _ringCounts; }
    bool hasVisibleCounts() const { return _visibleCountsValid; }

    // Non-blocking readback of the per-tile visibility flags of a completed
    // cull pass (frustum + Hi-Z phase 1/1.5): every render() snapshots
    // tileVisible into an 8-slot staging ring, and this poll consumes only
    // slots whose fence has already signalled, oldest first. Returns true
    // and fills *out with one 0/1 byte per tile; never stalls the pipeline.
    // The mask is a scheduling ORDERING hint, never a drop condition
    // (PARITY_ROADMAP 8.2 P0, round 26); a frame whose phase 1 was skipped
    // through the all-visible shortcut reads back as all-zero, which merely
    // defers the ordering benefit for that poll.
    bool pollTileVisibleMask(osg::GLExtensions* g, std::vector<uint8_t>* out);

    // Collects finished GL_TIME_ELAPSED results for the cull region into the
    // frame stats. Probes the query ring for results the GPU has already
    // produced, so the call never blocks; call it once per frame and read
    // avgGpuCullMs() at benchmark end.
    bool pollGpuCullMs(osg::GLExtensions* g);
    bool pollGpuDrawMs(osg::GLExtensions* g);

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

    // LOD classification (opt-in): instances below lodPx projected pixels are
    // counted per geometry. pixelScale = viewportHeight / (2 tan(fov/2)).
    // Threshold 0 disables the classification entirely.
    void setLodThreshold(float lodPx, float pixelScale)
    {
        _lodPx = lodPx;
        _pixelScale = pixelScale;
    }
    uint64_t readLodCount(osg::GLExtensions* g);

    // Interaction-only LOD proxy degrade (PARITY_ROADMAP 8.2 P0): px > 0
    // arms the proxy path for THIS frame - the cull classifies instances
    // below px projected pixels and routes them to the shared proxy list
    // (binding 10) instead of the per-geometry compact lists, and render()
    // appends a second indirect draw over the static 12-triangle cube, whose
    // quantized corners decode against each instance's geometry AABB. The
    // viewer sets this every frame: interacting frames pass the configured
    // threshold, idle frames pass 0 so the image at rest is bit-identical
    // to the full-geometry path. renderPick never degrades.
    void setLodProxy(float px) { _lodProxyPx = px; }
    float lodProxyPx() const { return _lodProxyPx; }

    // --- GPU Hi-Z occlusion (PARITY_ROADMAP 4.4) ---------------------------
    // The depth buffer of the finished frame is reduced into a max-depth
    // pyramid; the next frame's phase 1.5 tests every tile AABB against it.
    // updateHiZ() must be called after the scene draw (the viewer does it
    // right after render()), before the buffer swap.
    void setHiZEnabled(bool enabled) { _hizEnabled = enabled; }
    void setHizRetest(bool enabled, uint32_t maxCount = 0) { _hizRetest = enabled; _hizRetestMax = maxCount; }
    uint32_t lastHizRetestCount() const { return _lastHizRetestCount; }
    // Approximate per-instance alpha blending (unsorted, depth writes on).
    // Off by default: unsorted glass over a dark background reads as
    // missing geometry, and true sorted transparency is a roadmap item.
    void setAlphaBlend(bool enabled) { _alphaBlend = enabled; }
    // Feature edges (roadmap P0 "shaded with edges"): draws the crease and
    // boundary index section as GL_LINES after the triangle pass. Depth
    // writes stay disabled so the depth buffer - and every baseline frame
    // hash - matches the triangle-only image. Ignored for files without the
    // edge section (older v3 files).
    void setEdgesEnabled(bool enabled) { _edgesEnabled = enabled; }
    bool edgesEnabled() const { return _edgesEnabled; }
    // Display mode (roadmap P1): shaded / wireframe / monochrome. Separate
    // from the feature-edge switch, which overlays the shaded mode.
    void setDisplayMode(DisplayMode mode) { _displayMode = mode; }
    DisplayMode displayMode() const { return _displayMode; }

    // Per-instance selection mask (roadmap P1 multi-select). Uploads only
    // when the selection changes; the cull pass uses it for isolate mode and
    // the draw fragment shader for the highlight tint. count is clamped to
    // the instance count.
    void uploadSelection(osg::GLExtensions* g, const uint32_t* mask, size_t count);
    // Isolate mode: cull only selected instances. The mask must have been
    // uploaded for this to have any effect (all-zero = empty frame).
    void setIsolate(bool enabled) { _isolate = enabled; }
    bool isolate() const { return _isolate; }

    // Screen-space ambient occlusion (roadmap P1). Depth-only: reconstructs
    // normals from the depth gradient and multiplies the finished frame by
    // an AO factor through a fullscreen blend pass, so no scene color target
    // is required. Requires a single-sample depth buffer (disabled with MSAA
    // by the viewer). Radius is in world units.
    void setSsaoEnabled(bool enabled) { _ssaoEnabled = enabled; }
    void setSsaoRadius(float radius) { _ssaoRadius = std::max(0.0f, radius); }
    bool ssaoEnabled() const { return _ssaoEnabled; }

    // Key light for the PBR pass (roadmap P2 view controls). Direction is
    // world-space and normalized by the shader; intensity scales the
    // default warm-white light color. Defaults match the historical
    // hardcoded values, so images without explicit settings are unchanged.
    void setLighting(const float dir[3], float intensity)
    {
        _lightDir[0] = dir[0];
        _lightDir[1] = dir[1];
        _lightDir[2] = dir[2];
        _lightIntensity = intensity;
    }
    // Test hook: min/mean/max of the AO factor texture produced by the most
    // recent render (0 = fully occluded, 1 = open sky). Used by --ssao-test.
    // Unified render targets (forward + post-process / UE-style buffer set).
    // Main pass can still target default framebuffer; this struct owns shared
    // offscreen targets (color/depth/normal/velocity/ao/pingpong) for hybrid.
    struct RenderTargets {
        unsigned int sceneFbo = 0;
        unsigned int colorTex = 0;    // RGBA16F
        unsigned int depthTex = 0;    // D32F (shared: prepass/HiZ/SSAO)
        unsigned int depthFbo = 0;
        unsigned int normalTex = 0;   // RGBA16F (optional MRT)
        unsigned int velocityTex = 0;  // RG16F (optional)
        unsigned int aoTex = 0;       // R8
        unsigned int aoBlurTex = 0;   // R8
        unsigned int postTex = 0;     // RGBA16F ping-pong
        unsigned int historyTex[2] = {0, 0}; // RGBA16F TAA history
        unsigned int historyFbo[2] = {0, 0};
        int historyIndex = 0;
        bool historyValid = false;
        int width = 0;
        int height = 0;
        bool valid() const { return width > 0 && height > 0; }
    } _rt;
    bool readSsaoStats(osg::GLExtensions* g, float* outMin, float* outMean,
                       float* outMax);
    bool hizEnabled() const { return _hizEnabled; }
    void setOffscreenTargets(bool enabled) { _offscreenTargets = enabled; }
    bool offscreenTargets() const { return _offscreenTargets; }
    void setDepthPrepass(bool enabled) { _depthPrepass = enabled; }
    bool depthPrepass() const { return _depthPrepass; }
    void setMrtEnabled(bool enabled) { _mrtEnabled = enabled; }
    bool mrtEnabled() const { return _mrtEnabled; }
    void setTaaEnabled(bool enabled) { _taaEnabled = enabled; }
    bool taaEnabled() const { return _taaEnabled; }
    void resetTaaHistory() { _rt.historyValid = false; }
    void setTaaJitter(float jx, float jy, float pjx, float pjy) { _taaJitter[0]=jx; _taaJitter[1]=jy; _taaPrevJitter[0]=pjx; _taaPrevJitter[1]=pjy; }
    void releaseOptionalGpuResources(osg::GLExtensions* g);
    const RenderTargets& renderTargets() const { return _rt; }
    // eye is the camera position of the frame that was just drawn: the
    // pyramid is only valid for that viewpoint. When the camera moved since,
    // the tile test must not run - a stale pyramid culls tiles that are now
    // visible, and because the culled tile stays covered by other geometry
    // the depth buffer never changes, so the hole would persist forever.
    bool updateHiZ(osg::GLExtensions* g, int width, int height, const float eye[3]);

private:
    // Shader programs are model-independent: compiling them is ~27 ms and
    // doing it on every HUD model switch froze the frame loop. They are
    // compiled once per process and shared by all Pipeline instances; the
    // uniform locations below are resolved once alongside them. release()
    // deliberately leaves the shared programs alive.
    struct SharedPrograms
    {
        unsigned int reset = 0, tileCull = 0, cull = 0, draw = 0, pick = 0;
        // Post-cull instance gather (per-instance attribute draw path).
        unsigned int gather = 0;
        int uGatherChunkSize = -1, uGatherChunkCount = -1, uGatherInstanceCount = -1;
        int uGatherInstancesRef = -1, uGatherPageTableRef = -1, uGatherUseBindless = -1;
        int uUseInstanceAttributesDraw = -1, uUseInstanceAttributesPick = -1;
        // Hi-Z programs: depth->R32F, max reduction, tile test.
        unsigned int hizInit = 0, hizReduce = 0, hizTest = 0;
        // SSAO: depth -> R8 AO compute, fullscreen multiply composite.
        unsigned int ssao = 0, ssaoQuad = 0;
        unsigned int taa = 0;
        int uSsaoDepth = -1, uSsaoNormal = -1, uSsaoInvViewProj = -1, uSsaoSize = -1;
        int uSsaoCameraPos = -1, uSsaoRadius = -1, uSsaoIntensity = -1;
        int uSsaoPixelScale = -1, uSsaoUseNormalTex = -1, uSsaoAo = -1;
        int uTaaCurrent = -1, uTaaHistory = -1, uTaaVelocity = -1, uTaaHasHistory = -1, uTaaTexel = -1;
        int uTaaJitterUv = -1, uTaaPrevJitterUv = -1;
        int uViewProjCull = -1, uFrustum = -1, uDisableFrustum = -1;
        int uFrustumTile = -1, uDisableFrustumTile = -1;
        int uHasTiles = -1, uAllVisible = -1, uRetestOccluded = -1, uGroupsPerTile = -1;
        int uTileCount = -1, uTileSize = -1, uInstanceCount = -1;
        int uActiveTiles = -1;
        int uViewProjDraw = -1, uPrevViewProjDraw = -1, uViewProjPick = -1, uCameraPos = -1;
        int uChunkSizeCull = -1, uChunkCountCull = -1;
        int uChunkSizeDraw = -1, uChunkCountDraw = -1;
        int uInstancesRefCull = -1, uPageTableRefCull = -1, uUseBindlessCull = -1;
        int uInstancesRefDraw = -1, uPageTableRefDraw = -1, uUseBindlessDraw = -1;
        int uHasColors = -1, uHasColorsPick = -1;
        int uRoughness = -1, uMetalness = -1;
        int uLodPx = -1, uPixelScale = -1, uCameraPosCull = -1;
        int uProxyCmdIndex = -1;   // cull: proxy command slot, 0xFFFFFFFFu = off
        int uProxyDraw = -1;       // draw: 0 = proxy pass, -1 = full pass
        int uProxyDrawPick = -1;   // pick program copy of uProxyDraw
        int uEdgeCmdBase = -1;     // cull: first edge command, 0xFFFFFFFFu = off
        int uEdgeMode = -1;        // draw: 1 = flat feature-edge color
        int uMono = -1;            // draw: 1 = neutral albedo (monochrome mode)
        int uLightDir = -1, uLightIntensity = -1;
        int uIsolate = -1;         // cull: 1 = draw only selected instances
        // Hi-Z uniforms.
        int uHizDepth = -1, uHizOut = -1, uHizSize = -1;
        int uHizSrc = -1, uHizSrcSize = -1, uHizDst = -1;
        int uHizViewProj = -1, uHizFrustum = -1, uHizDisableFrustum = -1;
        int uHizLevels = -1, uHizFullSize = -1, uHizSamplers = -1;
        int uHizHasProxies = -1;
        bool ready = false;
    };
    static SharedPrograms& sharedPrograms();
    static bool compileSharedPrograms(osg::GLExtensions* g, std::string* error);

    // Resets the cull outputs of one ring slot on the GPU.
    void resetSlot(osg::GLExtensions* g, unsigned int countBuffer, unsigned int commandBuffer);

    // True when this frame armed the interaction LOD proxy AND the upload
    // provided the proxy resources. Shared by cull() and the draw pass so
    // the cull routing and the second MDI can never disagree.
    bool lodProxyActive() const
    {
        return _lodProxyPx > 0.0f && _buffers.cubeVao != 0 && _buffers.geometryCount > 0;
    }

    // Two-phase cull: phase 1 tests the tile AABBs against the frustum and
    // writes tileVisible; phase 2 runs one workgroup per tile and skips the
    // tiles phase 1 rejected. Files without a tile table fall back to the
    // thread-per-instance dispatch inside the same shader.
    // allowProxy gates the interaction LOD proxy path (render() passes the
    // frame decision, renderPick always false - picking never degrades).
    void cull(osg::GLExtensions* g, const float viewProj[16],
              const float frustum[24], const std::vector<uint8_t>& tileActivation,
              unsigned int countBuffer, unsigned int commandBuffer,
              bool allowProxy);

    const fvm::Model& _model;
    UploadedBuffers _buffers;

    // Hi-Z resources: one depth copy (GL_DEPTH_COMPONENT24, blitted from the
    // default framebuffer) and one R32F texture per pyramid level (depth
    // formats cannot be image units).
    // Camera position the current Hi-Z pyramid was built from.
    float _hizBuildEye[3] = {0.0f, 0.0f, 0.0f};
    bool _hizBuildEyeValid = false;
    float _lodPx = 0.0f;
    float _pixelScale = 0.0f;
    // Per-frame proxy decision from the viewer (see setLodProxy).
    float _lodProxyPx = 0.0f;
    float _lastCameraPos[3] = {0.0f, 0.0f, 0.0f};
    float _lightDir[3] = {0.45f, 0.8f, 0.35f};
    float _lightIntensity = 2.6f;
    bool _hizEnabled = false;
    bool _hizRetest = false;
    uint32_t _hizRetestMax = 0; // 0 = unlimited
    uint32_t _lastHizRetestCount = 0;
    bool _cullRetestPass = false;
    unsigned int _retestListSsbo = 0;
    size_t _retestListCapacity = 0;
    unsigned int _hizRetestBuildProgram = 0;
    int _uRetestBuildTileCount = -1;
    int _uRetestBuildMax = -1;
    bool _offscreenTargets = false;
    bool _depthPrepass = false;
    bool _mrtEnabled = false;
    bool _taaEnabled = false;
    float _taaJitter[2] = {0,0};
    float _taaPrevJitter[2] = {0,0};
    int _uPrevViewProj = -1;
    float _prevViewProj[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    bool _hasPrevViewProj = false;
    bool _alphaBlend = false;
    bool _edgesEnabled = false;
    DisplayMode _displayMode = DisplayMode::Shaded;
    bool _hizReady = false;
    int _hizW = 0;
    int _hizH = 0;
    int _hizLevels = 0;
    unsigned int _depthTex = 0;
    unsigned int _depthFbo = 0;
    // Size of the depth copy target (shared by Hi-Z and SSAO). createHiZ and
    // captureDepth both sync these so neither recreates the other's target.
    int _depthW = 0;
    int _depthH = 0;

    // SSAO resources: R8 AO factor texture and the empty VAO used by the
    // fullscreen composite triangle.
    bool _ssaoEnabled = false;
    float _ssaoRadius = 0.6f;
    unsigned int _ssaoTex = 0;
    int _ssaoW = 0;
    int _ssaoH = 0;
    unsigned int _emptyVao = 0;
    bool captureDepth(osg::GLExtensions* g, int width, int height);
    void resolveTaa(osg::GLExtensions* g, int width, int height);
    void renderSsao(osg::GLExtensions* g, int width, int height,
                    const float viewProj[16], const float cameraPos[3]);
    bool ensureRenderTargets(osg::GLExtensions* g, int width, int height);
    void destroyRenderTargets(osg::GLExtensions* g);
    unsigned int _hizTex[8] = {};
    bool createHiZ(osg::GLExtensions* g, int width, int height);
    void destroyHiZ(osg::GLExtensions* g);
    unsigned int _resetProgram = 0;
    unsigned int _tileCullProgram = 0;
    unsigned int _cullProgram = 0;
    unsigned int _gatherProgram = 0;
    unsigned int _drawProgram = 0;
    unsigned int _pickProgram = 0;
    int _uGatherChunkSize = -1, _uGatherChunkCount = -1, _uGatherInstanceCount = -1;
    int _uGatherInstancesRef = -1, _uGatherPageTableRef = -1, _uGatherUseBindless = -1;
    int _uUseInstanceAttributesDraw = -1, _uUseInstanceAttributesPick = -1;
    // Copies the visible compact-list instances into the attribute gather
    // buffer for the current ring slot. Runs after the cull dispatch.
    void gatherVisible(osg::GLExtensions* g, unsigned int countBuffer);
    int _uViewProjCull = -1;
    int _uFrustum = -1;
    int _uDisableFrustum = -1;
    int _uFrustumTile = -1;
    int _uDisableFrustumTile = -1;
    int _uHasTiles = -1;
    int _uAllVisible = -1;
    int _uRetestOccluded = -1;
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
    int _uChunkSizeCull = -1, _uChunkCountCull = -1;
    int _uChunkSizeDraw = -1, _uChunkCountDraw = -1;
    int _uInstancesRefCull = -1, _uPageTableRefCull = -1, _uUseBindlessCull = -1;
    int _uInstancesRefDraw = -1, _uPageTableRefDraw = -1, _uUseBindlessDraw = -1;
    int _uViewProjPick = -1;
    int _uCameraPos = -1;
    // Draw-path vertex-color gate (uHasColors). Resolved on every program
    // that links the instance vertex shader; set explicitly per frame.
    int _uHasColors = -1;
    int _uRoughness = -1;
    int _uMetalness = -1;
    int _uHasColorsPick = -1;
    // Proxy pass selector of the draw / pick programs (both link the shared
    // instance vertex shader, so each program has its own location).
    int _uProxyDraw = -1;
    int _uProxyDrawPick = -1;
    int _uEdgeCmdBase = -1;
    int _uEdgeMode = -1;
    int _uMono = -1;
    int _uLightDir = -1;
    int _uLightIntensity = -1;
    int _uIsolate = -1;
    bool _isolate = false;
    FrameStats _stats;
    bool _initialized = false;
    bool _frustumCulling = true;

    // Ring of cull outputs. Slot i holds the counts and draw commands of the
    // frame that used it, plus a fence that tells us when the GPU is done.
    int _ringSlot = 0;
    int _ringFilled = 0;
    // osg::GLsync, not the global GLsync: OSG's extension table uses its own
    // typedef, and the two are distinct types in the same translation unit.
    osg::GLsync _ringFence[UploadedBuffers::kFrameRingSlots] = {};
    std::vector<uint32_t> _ringCounts;
    bool _visibleCountsValid = false;
    // Staging buffer for the per-tile activation mask upload.
    std::vector<uint32_t> _tileUniform;

    // --- Hi-Z tile-visibility readback ring (scheduler ordering hint) ---
    // render() copies the shared tileVisible buffer into the next staging
    // slot right after the cull dispatches and drops a fence next to it;
    // pollTileVisibleMask reads only signalled, not-yet-consumed slots, so
    // the frame loop never waits on an in-flight copy. OSG 3.6.5's
    // GLExtensions does not expose glCopyBufferSubData, so the entry point
    // is resolved through WGL (see pipeline.cpp); a failed resolution
    // simply disables the readback - it is a hint, not a correctness path.
    unsigned int _tileMaskReadSsbo[UploadedBuffers::kFrameRingSlots] = {};
    osg::GLsync _tileMaskFence[UploadedBuffers::kFrameRingSlots] = {};
    bool _tileMaskConsumed[UploadedBuffers::kFrameRingSlots] = {};
    int _tileMaskSlot = 0;
    bool _tileMaskValid = false;
    std::vector<uint32_t> _tileMaskStaging;
    std::vector<uint8_t> _lastTileVisibleMask; // decoded 0/1 per tile (for retest)

    // GPU timing of the cull region. A small ring of GL_TIME_ELAPSED query
    // objects; a result is only read once the GPU has passed it, so the
    // collection never stalls the frame loop.
    static constexpr int kTimerSlots = 8;
    unsigned int _timerQuery[kTimerSlots] = {};
    unsigned int _drawQuery[kTimerSlots] = {};
    // GL query results stay readable until the slot is reused. Without an
    // explicit consumed flag pollGpu*Ms returns the same old result on every
    // call, so a short spike can drive the adaptive budget for eight frames.
    bool _cullQueryConsumed[kTimerSlots] = {};
    bool _drawQueryConsumed[kTimerSlots] = {};
    int _drawSlot = 0;
    // Timestamp pair around the phase-2 dispatch. GL_TIME_ELAPSED queries
    // cannot nest, so the inner measurement uses GL_TIMESTAMP markers, which
    // can interleave freely with the outer elapsed query.
    unsigned int _tsA[kTimerSlots] = {};
    unsigned int _tsB[kTimerSlots] = {};
    int _timerSlot = 0;
    int _tsSlot = 0;
    bool _timerActive = false;

    // Bindless buffer (NV_shader_buffer_load). Default-enabled when supported.
    bool _bindlessBufferSupported = false;
    uint64_t _instanceBufferAddr = 0;
    uint64_t _pageTableBufferAddr = 0;

public:
    struct InstanceResidencyManager {
        uint32_t chunkSize = 65536;
        uint32_t chunkCount = 0;
        uint32_t slotCount = 0; // resident pool slots (==chunkCount when uncapped)
        std::vector<int32_t> slotOfChunk;   // -1 = not resident
        std::vector<int32_t> chunkOfSlot;   // -1 = free
        std::vector<uint64_t> lastUse;
        uint64_t tick = 0;
        uint64_t loads = 0;
        uint64_t evictions = 0;
        uint64_t reloads = 0;
        uint32_t maxLoadsPerFrame = 0; // 0 = unlimited
        uint32_t loadsThisFrame = 0;
        uint32_t pendingChunks = 0; // needed but deferred this frame
        uint64_t uploads = 0;
        uint64_t uploadBytes = 0;
        uint64_t fenceCompleted = 0;
        double lastUploadMs = 0.0;
        double frameUploadMs = 0.0;
        uint64_t pendingBytes = 0;
        uint32_t queuedChunks = 0;
        size_t residentChunks() const { size_t n=0; for(auto v:slotOfChunk) if(v>=0) ++n; return n; }
        size_t residentBytes() const { return residentChunks() * (size_t)chunkSize * sizeof(InstanceRecord); }
        size_t poolBytes() const { return (size_t)slotCount * (size_t)chunkSize * sizeof(InstanceRecord); }
    };
    const InstanceResidencyManager& instanceResidency() const { return _instResidency; }
    uint32_t ensureInstanceChunksResident(osg::GLExtensions* g, uint32_t begin, uint32_t end);
    uint32_t ensureChunksForActivation(osg::GLExtensions* g, const fvm::Model& model, const std::vector<uint8_t>& activation);
    void setInstancePoolSlots(uint32_t slots); // 0 = all
    void configureInstanceResidency(uint32_t chunkSize, uint32_t maxSlots);
    void setInstanceMaxLoadsPerFrame(uint32_t n) { _instResidency.maxLoadsPerFrame = n; }
private:
    InstanceResidencyManager _instResidency;
    const fvm::Instance* _instSrc = nullptr;
    uint32_t _instSrcCount = 0;
    const fvm::TileRecord* _tileSrc = nullptr;
    uint32_t _tileSrcCount = 0;
    unsigned int _uploadPbo[2] = {0, 0};
    void* _uploadFence[2] = {nullptr, nullptr};
    void* _uploadPboPtr[2] = {nullptr, nullptr};
    size_t _uploadPboBytes[2] = {0, 0};
    int _uploadPboSlot = 0;
    std::vector<uint32_t> _instUploadQueue; // explicit chunk queue

public:
    struct GeometryResidencyManager {
        bool resident = true;
        size_t bytes = 0;
        uint64_t loads = 0;
        uint64_t evictions = 0;
        // Chunked slab residency (real VRAM-bounded when enabled).
        bool chunked = false;
        uint32_t chunkGeom = 64; // geometries per chunk
        uint32_t chunkCount = 0;
        uint32_t slotCount = 0;
        std::vector<int32_t> slotOfChunk;
        std::vector<int32_t> chunkOfSlot;
        std::vector<uint64_t> lastUse;
        uint64_t tick = 0;
        size_t residentChunkCount = 0;
        size_t slabVertexBytes = 0;
        size_t slabIndexBytes = 0;
    };
    struct GeomChunkInfo { uint32_t firstGeom=0; uint32_t geomCount=0; uint32_t vertexStart=0; uint32_t vertexCount=0; uint32_t indexStart=0; uint32_t indexCount=0; uint32_t edgeStart=0; uint32_t edgeCount=0; };
    std::vector<GeomChunkInfo> _geomChunks;
    std::vector<GeometryRecord> _geomRecordsOrig;
    const GeometryResidencyManager& geometryResidency() const { return _geomResidency; }
    bool ensureGeometryResident(osg::GLExtensions* g);
    void evictGeometryBuffers(osg::GLExtensions* g);
    void setGeometryBudgetMb(int mb) { _geomBudgetMb = mb; }
    void configureGeometrySlab(uint32_t chunkGeomCount, uint32_t maxSlots);
    bool initGeometrySlab(osg::GLExtensions* g, uint32_t chunkGeomCount, uint32_t maxSlots);
    bool ensureGeometryChunkResident(osg::GLExtensions* g, uint32_t chunkIdx);
    uint32_t ensureGeometryForActive(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation);
private:
    GeometryResidencyManager _geomResidency;
    int _geomBudgetMb = 0;
    bool _geomBudgetEvicted = false;
public:
    bool geomBudgetEvicted() const { return _geomBudgetEvicted; }
    void setGeomBudgetEvicted(bool v) { _geomBudgetEvicted = v; }
private:

    // --- Upstream geometry/tile residency (kept alongside the chunked
    // instance pool so both paths remain available). ---
    // --- GPU buffer residency (P1 out-of-core) -----------------------------
    // Geometry data uploaded on demand; evicted by LRU when budget exceeded.
    // Tile instance/color ranges uploaded on demand when tile activated, marked
    // evicted when scheduler deactivates tile.
public:
    struct ResidencyStats
    {
        size_t residentGeometries = 0;
        size_t residentGeometryBytes = 0;
        size_t evictedGeometries = 0;
        size_t geometryUploads = 0;
        size_t residentTiles = 0;
        size_t evictedTiles = 0;
        size_t tileUploads = 0;
        size_t tileReuploads = 0;
    };
    void setGeometryResidencyBudget(size_t bytes) { _geomResidencyBudgetBytes = bytes; }
    const ResidencyStats& residencyStats() const { return _residency; }
    void ensureResidency(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation);
private:
    struct GeomResidency
    {
        bool resident = false;
        uint64_t lastUse = 0;
        size_t posBytes = 0, normBytes = 0, idxBytes = 0, edgeBytes = 0, triBytes = 0;
        size_t totalBytes = 0;
        uint32_t baseVertex = 0;
        uint32_t firstIndex = 0;
    };
    struct TileResidency
    {
        bool resident = false;
        uint64_t lastUse = 0;
    };
    bool ensureGeometryResident(osg::GLExtensions* g, size_t geomIndex);
    void evictGeometry(osg::GLExtensions* g, size_t geomIndex);
    void uploadGeometryData(osg::GLExtensions* g, size_t geomIndex);
    void updateGeometryGpuRecord(osg::GLExtensions* g, size_t geomIndex);

    std::vector<GeomResidency> _geomRes;
    std::vector<TileResidency> _tileRes;
    std::vector<std::vector<uint32_t>> _tileGeomRefs;
    std::vector<uint8_t> _geomNeeded;
    ResidencyStats _residency;
    size_t _geomResidencyBudgetBytes = 0;
    size_t _geomResidentBytes = 0;
    uint64_t _residencyFrame = 0;
    std::vector<GeometryRecord> _geomRecordsCpu;
    std::vector<DrawElementsIndirectCommand> _geomCommandsCpu;
    std::vector<DrawElementsIndirectCommand> _edgeCommandsCpu;
    bool _residencyInitialized = false;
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

    void setBudget(size_t budget) { _budget = budget; }

    // Working-set cap (0 = unlimited). Once the active instance count exceeds
    // the cap, tiles that are outside the frustum and have not been visible
    // for a grace period are deactivated, oldest first. Eviction only touches
    // off-screen tiles, so nothing pops; turning back re-streams them.
    void setMaxActive(size_t maxActive) { _maxActive = maxActive; }
    void setEvictGraceSeconds(double s) { _evictGraceSeconds = s; }
    // Hard cap mode: when over cap, evict off-frustum tiles immediately (no
    // 3s grace) so the cap is meaningful under camera motion. On-screen tiles
    // are still protected to avoid popping.
    void setHardMaxActive(bool enabled) { _hardMaxActive = enabled; }
    bool hardMaxActive() const { return _hardMaxActive; }
    size_t evictedTilesLastUpdate() const { return _evictedLastUpdate; }
    size_t evictedTilesTotal() const { return _evictedTotal; }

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

private:
    const fvm::Model& _model;
    size_t _budget;
    size_t _activeInstances = 0;
    size_t _activeTiles = 0;
    size_t _maxActive = 0;
    double _evictGraceSeconds = 3.0;
    size_t _evictedLastUpdate = 0;
    size_t _evictedTotal = 0;
    bool _hardMaxActive = false;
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
    // Per-tile estimated render cost (triangle-weighted units). Used when
    // cost-weighted budget is enabled; falls back to instance count.
    std::vector<uint32_t> _tileCost;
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
};

} // namespace gpu
