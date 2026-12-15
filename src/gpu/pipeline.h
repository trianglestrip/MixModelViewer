#pragma once

#include "fvm_format.h"
#include "gl_core.h"
#include "gpu_resources.h"

#include <cstdint>
#include <future>
#include <string>
#include <string_view>
#include <unordered_map>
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
    // Build-side gate: static viewpoints reuse the pyramid instead of
    // rebuilding it every frame. hizBuildFrames counts real rebuilds,
    // hizReusedFrames counts frames the gate skipped.
    uint32_t hizBuildFrames = 0;
    uint32_t hizReusedFrames = 0;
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


// Pick target (pick_target.h) is only referenced by pointer here; keeping the
// definition out of this header avoids pulling the render-target class into
// every pipeline translation unit.
class PickTarget;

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

    // Report-friendly view of the GPU allocations. The viewer reads only
    // these numbers for its HUD/summary/VRAM-budget decisions, so it does
    // not need the full UploadedBuffers layout.
    struct TexturePoolReport
    {
        size_t layers = 0;
        size_t entryCount = 0;
        std::vector<uint32_t> residentEntries; // texture ids with a resident layer
    };
    struct MemoryReport
    {
        uint64_t glBufferBytes = 0;
        uint64_t textureBytes = 0;
        bool textureArraysCreated = false;
        TexturePoolReport texturePools[2];
    };
    MemoryReport memoryReport() const;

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
    // Re-apply recorded setVisible overrides to a freshly uploaded chunk
    // slot (chunk uploads copy from the mmap source, which knows nothing
    // about runtime visibility changes).
    void applyVisibleOverrides(osg::GLExtensions* g, uint32_t chunk, int32_t slot);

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
    // GPU two-pass occlusion rescue (opt-in): after the pass-1 draw the depth
    // is reduced into a fresh pyramid, the Hi-Z-rejected candidates are
    // re-tested and the rescued instances are drawn through the rescue
    // command segment. Costs one extra pyramid build and a small second draw.
    void setHizRescue(bool enabled) { _hizRescue = enabled; }
    bool hizRescue() const { return _hizRescue; }
    // Sum of the rescue count segment (blocking readback; benchmark/validate
    // only). > 0 proves the rescue pass actually appended instances.
    uint64_t readRescueCount(osg::GLExtensions* g);
    // Number of tiles in the rejected-candidate list (blocking readback).
    uint32_t readRescueCandidateCount(osg::GLExtensions* g);
    // Two-pass transparency: opaque geometries first (depth writes on), then
    // transparent-classified geometries far-to-near with blending and depth
    // writes off (see UploadedBuffers::transparentGeometries). Enabled by
    // default; models without any transparent geometry keep the legacy
    // single-draw path untouched. --no-alpha-blend forces the legacy path
    // (glass renders opaque).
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
    // True when the last draw sampled textures (texture array + UV buffer
    // available). Reported by the viewer summary; false for texture-less files.
    bool texturesActive() const { return _texturesActive; }
    // Items visited by the texture-LRU touch pass in the last frame.
    size_t textureScanItems() const { return _texScanItems; }

    // Screen-space ambient occlusion (roadmap P1). Depth-only: reconstructs
    // normals from the depth gradient and multiplies the finished frame by
    // an AO factor through a fullscreen blend pass, so no scene color target
    // is required. Requires a single-sample depth buffer (disabled with MSAA
    // by the viewer). Radius is in world units.
    void setSsaoEnabled(bool enabled) { _ssaoEnabled = enabled; }
    // GTAO quality: slices x steps (defaults 2 x 6). Higher = less noise.
    void setSsaoIntensity(float intensity) { _ssaoIntensity = std::clamp(intensity, 0.0f, 1.0f); }
    void setSsaoQuality(int slices, int steps)
    {
        _ssaoSlices = std::clamp(slices, 1, 8);
        _ssaoSteps = std::clamp(steps, 2, 16);
    }
    void setSsaoRadius(float radius) { _ssaoRadius = std::max(0.0f, radius); }
    // Image-based ambient: SH irradiance of the procedural sky, projected
    // once on the CPU. 0 disables it (analytic hemisphere fallback).
    void setSkyAmbient(float intensity);
    bool ssaoEnabled() const { return _ssaoEnabled; }

    // Environment IBL (optional). "none" keeps the procedural-sky SH ambient
    // and the solid clear color (bit-identical default path). A built-in
    // preset (studio / sunset / overcast / night) or a Radiance .hdr path
    // uploads an equirectangular environment, projects its diffuse
    // irradiance into the SH coefficients, prefilters a specular cubemap
    // (GGX split-sum + BRDF LUT) and can draw the environment as the
    // background. Requires a current GL context (call after initialize()).
    bool setEnvironment(osg::GLExtensions* g, const std::string& name, std::string* error);
    void setEnvironmentBackground(bool enabled) { _envBackground = enabled; }
    bool environmentActive() const { return _envActive; }
    bool environmentBackground() const { return _envBackground; }
    const std::string& environmentName() const { return _envName; }
    // Radiance multiplier for the IBL and the background (default 1).
    void setEnvironmentIntensity(float intensity) { _envIntensity = std::max(0.0f, intensity); }
    float environmentIntensity() const { return _envIntensity; }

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
    // Distance fog (roadmap P2): blends the shaded color toward fogColor
    // between start and end (world units). Disabled by default, so the
    // baseline image and hashes are unchanged.
    void setFog(bool enabled, float start, float end, const float color[3])
    {
        _fogEnabled = enabled;
        _fogStart = start;
        _fogEnd = end;
        _fogColor[0] = color[0];
        _fogColor[1] = color[1];
        _fogColor[2] = color[2];
    }
    // Section plane (roadmap P2): discards world positions on one side of
    // dot(world, axis) == value. The cull pass rejects instances whose whole
    // sphere is on the removed side; the fragment stage discards the rest.
    void setClipPlane(bool enabled, int axis, float value, bool invert)
    {
        _clipEnabled = enabled;
        _clipAxis = axis;
        _clipValue = value;
        _clipInvert = invert;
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
        // Weighted blended OIT targets (transparent pass): accumulation and
        // revealage. The depth attachment is the shared scene depth texture.
        unsigned int oitFbo = 0;
        unsigned int oitAccumTex = 0;  // RGBA16F
        unsigned int oitRevealTex = 0; // R16F
        unsigned int historyTex[2] = {0, 0}; // RGBA16F TAA history
        unsigned int historyFbo[2] = {0, 0};
        int historyIndex = 0;
        bool historyValid = false;
        // Directional-light shadow map: window-independent depth-only target.
        static constexpr int kShadowSize = 2048;
        unsigned int shadowFbo = 0;
        unsigned int shadowTex = 0;
        int width = 0;
        int height = 0;
        bool valid() const { return width > 0 && height > 0; }
    } _rt;
    bool readSsaoStats(osg::GLExtensions* g, float* outMin, float* outMean,
                       float* outMax);
    bool hizEnabled() const { return _hizEnabled; }
    void setOffscreenTargets(bool enabled) { _offscreenTargets = enabled; }
    // Weighted blended OIT for the transparent pass (requires the offscreen
    // targets; default off).
    // Compact-list slot cap per geometry (0 = no cap). Must be set before
    // initialize(): the gather/slot buffers are sized once at upload.
    void setGatherSlotCap(uint32_t cap) { _gatherSlotCap = cap; }
    uint32_t gatherSlotCap() const { return _gatherSlotCap; }
    void setOitEnabled(bool enabled) { _oitEnabled = enabled; }
    bool oitEnabled() const { return _oitEnabled; }
    // Offscreen render scale (0.1..1). The scene targets and the Hi-Z depth
    // capture shrink; the final blit upscales to the window. Picking and the
    // HUD stay at native resolution.
    void setRenderScale(float scale)
    {
        _renderScale = std::clamp(scale, 0.1f, 1.0f);
    }
    float renderScale() const { return _renderScale; }
    // Scaled scene size for a window size (the Hi-Z capture must match).
    int scaledWidth(int width) const { return std::max(1, static_cast<int>(width * _renderScale + 0.5f)); }
    int scaledHeight(int height) const { return std::max(1, static_cast<int>(height * _renderScale + 0.5f)); }
    bool offscreenTargets() const { return _offscreenTargets; }
    // Scene targets actually exist for the current size; offscreenTargets()
    // alone does not guarantee a successful allocation.
    bool renderTargetsValid() const { return _rt.valid(); }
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
        // Transparent-pass command permutation (order[j] -> sorted commands).
        unsigned int transparentCopy = 0;
        int uTransparentCopyCount = -1;
        int uTransparentCopyUseGather = -1;
        // Transparent per-instance sort (compact gather -> far-to-near block).
        unsigned int transparentSort = 0;
        int uTransparentSortCamera = -1;
        int uGatherChunkSize = -1, uGatherChunkCount = -1, uGatherInstanceCount = -1;
        int uGatherInstancesRef = -1, uGatherPageTableRef = -1, uGatherUseBindless = -1;
        int uGatherRescueCountBase = -1;
        int uUseInstanceAttributesDraw = -1, uUseInstanceAttributesPick = -1;
        // Hi-Z programs: depth->R32F, max reduction, tile test.
        unsigned int hizInit = 0, hizReduce = 0, hizTest = 0;
        // SSAO: depth -> R8 AO compute, fullscreen multiply composite.
        unsigned int ssao = 0, ssaoDenoise = 0, ssaoQuad = 0;
        unsigned int taa = 0;
        unsigned int oitComposite = 0;
        // Environment IBL: GGX prefilter, BRDF LUT, background sky.
        unsigned int envPrefilter = 0, envBrdf = 0, envBackground = 0;
        int uEnvPrefilterEnv = -1, uEnvPrefilterFace = -1, uEnvPrefilterSize = -1, uEnvPrefilterRoughness = -1;
        int uEnvBrdfSize = -1;
        int uEnvBgEnv = -1, uEnvBgInvViewProj = -1, uEnvBgViewProj = -1;
        int uEnvBgPrevViewProj = -1, uEnvBgCameraPos = -1, uEnvBgHasVelocity = -1;
        int uEnvBgIntensity = -1;
        int uEnvEnabled = -1, uEnvSpec = -1, uEnvBrdf = -1, uEnvMips = -1, uEnvIntensity = -1;
        int uSsaoDepth = -1, uSsaoNormal = -1, uSsaoInvViewProj = -1, uSsaoSize = -1;
        int uSsaoCameraPos = -1, uSsaoRadius = -1, uSsaoIntensity = -1;
        int uSsaoPixelScale = -1, uSsaoUseNormalTex = -1, uSsaoAo = -1;
        int uSsaoDenoiseAo = -1, uSsaoDenoiseDepth = -1, uSsaoDenoiseSize = -1;
        int uSsaoSlices = -1, uSsaoSteps = -1;
        int uTaaCurrent = -1, uTaaHistory = -1, uTaaVelocity = -1, uTaaHasHistory = -1, uTaaTexel = -1;
        int uTaaJitterUv = -1, uTaaPrevJitterUv = -1;
        int uOitAccum = -1, uOitReveal = -1, uOit = -1;
        int uViewProjCull = -1, uFrustum = -1, uDisableFrustum = -1;
        int uFrustumTile = -1, uDisableFrustumTile = -1;
        int uHasTiles = -1, uAllVisible = -1, uRetestOccluded = -1, uGroupsPerTile = -1;
        int uFlatDispatch = -1;
        int uCommandBase = -1, uCountBase = -1, uRescuePass = -1;
        int uTileCount = -1, uTileSize = -1, uInstanceCount = -1;
        int uActiveTiles = -1;
        int uViewProjDraw = -1, uPrevViewProjDraw = -1, uViewProjPick = -1, uCameraPos = -1;
        int uChunkSizeCull = -1, uChunkCountCull = -1;
        int uChunkSizeDraw = -1, uChunkCountDraw = -1;
        int uInstancesRefCull = -1, uPageTableRefCull = -1, uUseBindlessCull = -1;
        int uInstancesRefDraw = -1, uPageTableRefDraw = -1, uUseBindlessDraw = -1;
        int uHasColors = -1, uHasColorsPick = -1;
        int uHasMaterials = -1, uHasMaterialsPick = -1;
        int uHasTriColors = -1, uHasTriColorsPick = -1;
        int uTextures0 = -1, uTextures1 = -1, uHasTextures = -1;
        int uRoughness = -1, uMetalness = -1;
        // Image-based ambient (SH irradiance + intensity gate).
        int uSh = -1, uAmbientIntensity = -1;
        // Directional shadow map and its light-space matrix.
        int uShadowMap = -1, uLightViewProj = -1, uShadowEnabled = -1, uShadowPass = -1;
        int uLodPx = -1, uPixelScale = -1, uCameraPosCull = -1;
        int uClipEnabledCull = -1, uClipAxisCull = -1, uClipValueCull = -1, uClipInvertCull = -1;
        int uProxyCmdIndex = -1;   // cull: proxy command slot, 0xFFFFFFFFu = off
        int uProxyDraw = -1;       // draw: 0 = proxy pass, -1 = full pass
        int uProxyDrawPick = -1;   // pick program copy of uProxyDraw
        int uEdgeCmdBase = -1;     // cull: first edge command, 0xFFFFFFFFu = off
        int uEdgeMode = -1;        // draw: 1 = flat feature-edge color
        int uMono = -1;            // draw: 1 = neutral albedo (monochrome mode)
        int uMonoAlbedo = -1;      // draw: monochrome albedo value
        int uLightDir = -1, uLightIntensity = -1;
        int uFogEnabled = -1, uFogStart = -1, uFogEnd = -1, uFogColor = -1;
        int uClipEnabled = -1, uClipAxis = -1, uClipValue = -1, uClipInvert = -1;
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

    // All draw-state SSBO/texture bindings in one place (shared by the main,
    // rescue, transparent and pick draws; see the definition for why the
    // later draws must re-run it).
    void bindDrawBuffers(osg::GLExtensions* g);

    // Draw sub-passes extracted from render() (pipeline_draw.cpp).
    void drawTriangleRuns(osg::GLExtensions* g, uint32_t segmentBase, bool twoPassTransparent);
    bool drawEdgesPass(osg::GLExtensions* g, bool twoPassTransparent, bool gatherDraw);
    void drawProxyPass(osg::GLExtensions* g, bool wireframe, bool gatherDraw);
    bool drawRescuePass(osg::GLExtensions* g, int slot, const float viewProj[16],
                        const float frustum[24], const std::vector<uint8_t>& tileActivation,
                        const float cameraPos[3], int width, int height,
                        bool twoPassTransparent, bool wireframe);
    void drawTransparentPass(osg::GLExtensions* g, int slot, const float cameraPos[3],
                             bool gatherDraw, bool wireframe, bool rescueDrawn,
                             bool mrtIndexedBlend);

    // Per-frame residency preparation extracted from render()
    // (pipeline_residency.cpp).
    void ensureFrameResidency(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation,
                              const float cameraPos[3]);

    // Cull phase 1 (tile frustum/Hi-Z test) extracted from cull()
    // (pipeline_cull.cpp); returns the allVisible shortcut result.
    bool cullTilePhase(osg::GLExtensions* g, const float viewProj[16], const float frustum[24]);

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
              bool allowProxy, bool rescue = false);

    const fvm::Model& _model;
    UploadedBuffers _buffers;

    // Hi-Z resources: one depth copy (GL_DEPTH_COMPONENT24, blitted from the
    // default framebuffer) and one R32F texture per pyramid level (depth
    // formats cannot be image units).
    // Camera position the current Hi-Z pyramid was built from.
    float _hizBuildEye[3] = {0.0f, 0.0f, 0.0f};
    bool _hizBuildEyeValid = false;
    // Scene-content change: forces one pyramid rebuild even if the camera is
    // still. Distinct from _hizReady so cull() keeps its existing "usable"
    // semantics (a still camera may keep using the current pyramid this frame).
    bool _hizDirty = false;
    // Static-viewpoint tile-mask cache. The Hi-Z tile test is a pure function
    // of the pyramid, the eye and the (static) tile/proxy AABBs, so a still
    // camera reuses the previous dispatch's result instead of resampling every
    // tile each frame. Invalidated by any pyramid rebuild (_hizBuildSeq).
    bool _tileMaskCached = false;
    uint64_t _hizBuildSeq = 0;
    uint64_t _tileMaskHizSeq = 0;
    // View-projection the cached mask was produced with. Guards projection-only
    // changes (resize, FOV, jitter) that leave the eye untouched.
    float _tileMaskViewProj[16] = {};
    // A tile pass actually ran this frame (mask content is fresh). Gates the
    // tileVisible/tileDrawn snapshot into the scheduler readback ring: when no
    // pass ran the buffer holds an older but still valid mask, and copying it
    // again would only burn bandwidth.
    bool _tilePassRan = false;
    float _lodPx = 0.0f;
    float _pixelScale = 0.0f;
    // Per-frame proxy decision from the viewer (see setLodProxy).
    float _lodProxyPx = 0.0f;
    float _lastCameraPos[3] = {0.0f, 0.0f, 0.0f};
    float _lightDir[3] = {0.45f, 0.8f, 0.35f};
    float _lightIntensity = 2.6f;
    bool _fogEnabled = false;
    float _fogStart = 50.0f;
    float _fogEnd = 200.0f;
    float _fogColor[3] = {0.055f, 0.065f, 0.085f};
    bool _clipEnabled = false;
    int _clipAxis = 0;
    float _clipValue = 0.0f;
    bool _clipInvert = false;
    bool _hizEnabled = false;
    bool _hizRetest = false;
    bool _hizRescue = false;
    // Set when the rescue pass already rebuilt the pyramid inside render(),
    // so the viewer's post-render updateHiZ call can skip the duplicate build.
    bool _hizFreshForFrame = false;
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
    // Cached far-to-near transparent geometry order. Rebuilt only when the
    // camera moved materially since the last sort (per-frame copy+sort of
    // the classification list was pure overhead for static cameras).
    std::vector<uint32_t> _transparentOrder;
    float _transparentSortEye[3] = {0.0f, 0.0f, 0.0f};
    float _transparentSortRadius = 0.0f;
    bool _transparentSortValid = false;
    // The order SSBO mirrors _transparentOrder; re-uploaded only after a
    // re-sort (the order buffer feeds the command permutation compute pass).
    bool _transparentOrderDirty = true;
    // True when the last transparent draw used the per-instance sort buffer
    // (validate compares the scratch commands' baseInstance against its
    // per-geometry offset table instead of the main gather offsets).
    bool _transparentSortUsed = false;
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
    unsigned int _ssaoTex = 0;      // raw GTAO term
    unsigned int _ssaoFinalTex = 0; // after the 5x5 denoise (composited)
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
    unsigned int _transparentCopyProgram = 0;
    unsigned int _transparentSortProgram = 0;
    unsigned int _drawProgram = 0;
    unsigned int _pickProgram = 0;
    int _uTransparentCopyCount = -1;
    int _uOit = -1;
    float _ssaoIntensity = 1.0f;
    int _ssaoSlices = 2;
    int _ssaoSteps = 6;
    int _uOitAccum = -1;
    int _uOitReveal = -1;
    bool _oitEnabled = false;
    float _renderScale = 1.0f;
    uint32_t _gatherSlotCap = 0;
    unsigned int _oitCompositeProgram = 0;
    int _uTransparentSortCamera = -1;
    int _uTransparentCopyUseGather = -1;
    int _uGatherChunkSize = -1, _uGatherChunkCount = -1, _uGatherInstanceCount = -1;
    int _uGatherInstancesRef = -1, _uGatherPageTableRef = -1, _uGatherUseBindless = -1;
    int _uGatherRescueCountBase = -1;
    int _uUseInstanceAttributesDraw = -1, _uUseInstanceAttributesPick = -1;
    // Copies the visible compact-list instances into the attribute gather
    // buffer for the current ring slot. Runs after the cull dispatch.
    // rescueCountBase != 0xFFFFFFFF: the rescue segment (index G) is the
    // authoritative per-geometry count, covering pass-1 and appended slots.
    void gatherVisible(osg::GLExtensions* g, unsigned int countBuffer,
                       uint32_t rescueCountBase = 0xFFFFFFFFu);
    // Uploads/evicts texture layers so every entry referenced by a material is
    // resident (LRU within the pool's layer count).
    void ensureTexturesResident(osg::GLExtensions* g);
    int _uViewProjCull = -1;
    int _uFrustum = -1;
    int _uDisableFrustum = -1;
    int _uFrustumTile = -1;
    int _uDisableFrustumTile = -1;
    int _uHasTiles = -1;
    int _uClipEnabledCull = -1, _uClipAxisCull = -1, _uClipValueCull = -1, _uClipInvertCull = -1;
    int _uAllVisible = -1;
    int _uRetestOccluded = -1;
    int _uCommandBase = -1;
    int _uCountBase = -1;
    int _uRescuePass = -1;
    int _uGroupsPerTile = -1;
    int _uFlatDispatch = -1;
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
    // Image-based ambient: SH irradiance coefficients (9 x rgb, z-up world)
    // and the intensity gate. Computed once from the procedural sky.
    int _uSh = -1;
    int _uAmbientIntensity = -1;
    float _sh[27] = {};
    float _ambientIntensity = 0.0f;
    bool _shComputed = false;
    // Procedural-sky SH snapshot, restored when the environment is disabled.
    float _shSky[27] = {};
    // Environment IBL resources (see setEnvironment).
    unsigned int _envEquirectTex = 0;
    unsigned int _envSpecCube = 0;
    unsigned int _envBrdfLut = 0;
    int _envCubeSize = 128;
    int _envCubeMips = 6;
    bool _envActive = false;
    bool _envBackground = true;
    float _envIntensity = 1.0f;
    std::string _envName = "none";
    float _envSh[27] = {};
    void destroyEnvironment(osg::GLExtensions* g);
    void renderEnvironmentBackground(osg::GLExtensions* g, const float viewProj[16],
                                    const float prevViewProj[16], const float cameraPos[3]);
    int _uEnvEnabled = -1, _uEnvSpec = -1, _uEnvBrdf = -1, _uEnvMips = -1, _uEnvIntensity = -1;
    // Directional shadow map: depth pass reusing the gathered draw, then a
    // 3x3 PCF lookup in the fragment shader. Enabled by Feature::Shadows.
    void setShadowsEnabled(bool enabled) { _shadowsEnabled = enabled; }
    bool _shadowsEnabled = true;
    float _shadowViewProj[16] = {};
    int _uShadowMap = -1;
    int _uLightViewProj = -1;
    int _uShadowEnabled = -1;
    int _uShadowPass = -1;
    int _uHasColorsPick = -1;
    int _uHasMaterials = -1;
    int _uHasMaterialsPick = -1;
    int _uHasTriColors = -1;
    int _uHasTriColorsPick = -1;
    int _uTextures = -1;
    int _uTextures1 = -1;
    int _uHasTextures = -1;
    // Proxy pass selector of the draw / pick programs (both link the shared
    // instance vertex shader, so each program has its own location).
    int _uProxyDraw = -1;
    int _uProxyDrawPick = -1;
    int _uEdgeCmdBase = -1;
    int _uEdgeMode = -1;
    int _uMono = -1;
    int _uMonoAlbedo = -1;
    int _uLightDir = -1;
    int _uLightIntensity = -1;
    int _uFogEnabled = -1, _uFogStart = -1, _uFogEnd = -1, _uFogColor = -1;
    int _uClipEnabled = -1, _uClipAxis = -1, _uClipValue = -1, _uClipInvert = -1;
    int _uIsolate = -1;
    bool _isolate = false;
    bool _texturesActive = false;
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
public:
    // Visible proxy boxes per tile (0..8) from the last polled Hi-Z snapshot:
    // a cheap pixel-coverage estimate (8 = the whole tile AABB is visible).
    const std::vector<uint8_t>& lastTileCoverage() const { return _lastTileCoverage; }
    // Post-cull visible instance count per tile from the last polled
    // snapshot (0 for tiles that were inactive that frame).
    const std::vector<uint32_t>& lastTileDrawn() const { return _lastTileDrawn; }
private:
    std::vector<uint8_t> _lastTileCoverage;
    std::vector<uint32_t> _lastTileDrawn;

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
        // Queueing latency (in residency ticks ~ frames) from first request
        // to slot assignment, OSG DatabasePager-style merge-latency stats.
        std::vector<uint64_t> queuedTick;
        uint64_t latMin = UINT64_MAX;
        uint64_t latMax = 0;
        uint64_t latTotal = 0;
        uint64_t latCount = 0;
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
    void recordChunkResident(uint32_t chunk);
    uint32_t ensureChunksForActivation(osg::GLExtensions* g, const fvm::Model& model, const std::vector<uint8_t>& activation);
    // Cross-module residency priority: the scheduler's per-tile screen
    // priority. When set (non-empty), the active-tile load order in render()
    // follows it (higher first, 0 = off-frustum last) instead of the local
    // HiZ-visible/eye-distance heuristic. Copied only when `version` differs
    // from the last applied version (the scheduler bumps it per re-sort; the
    // vector is unchanged otherwise and T-sized copies every frame were pure
    // overhead on 77.5k-tile models).
    void setTileLoadPriority(const std::vector<float>* priorities,
                             uint64_t version = UINT64_MAX);
    // Scheduler priority order (highest first). When set, the instance-chunk
    // load order walks it in O(T) instead of sorting the active set.
    void setTileLoadOrder(const std::vector<uint32_t>* order,
                          uint64_t version = UINT64_MAX);
    void setInstancePoolSlots(uint32_t slots); // 0 = all
    void configureInstanceResidency(uint32_t chunkSize, uint32_t maxSlots);
    // Residency fact for the scheduler's IO cost term: true when every
    // instance chunk covering this tile's range is resident (or the pool is
    // unchunked). A false means activating the tile must upload first.
    bool tileInstanceChunksResident(uint32_t tile) const;
    void setInstanceMaxLoadsPerFrame(uint32_t n) { _instResidency.maxLoadsPerFrame = n; }
    // Opt-in deferred cross-frame GL copy of instance chunk uploads.
    void setDeferUpload(bool enabled) { _deferUpload = enabled; }
    bool deferUpload() const { return _deferUpload; }
private:
    InstanceResidencyManager _instResidency;
    // Runtime visibility overrides by logical instance id (setVisible);
    // translated through the page table on write and re-applied after every
    // chunk (re)upload so eviction/reload cannot resurrect hidden instances.
    std::unordered_map<uint32_t, uint32_t> _visibleOverrides;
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

    // Deferred cross-frame copy (opt-in, --defer-upload): a chunk is staged
    // into a persistent PBO in one call and the PBO -> instance SSBO copy is
    // issued in the NEXT call, once its fence is ready, so the copy overlaps
    // the frame work in between.
    struct DeferredUpload
    {
        bool active = false;
        uint32_t chunk = 0;
        int pboSlot = -1;
        uint32_t dstBytes = 0;
        uint32_t srcBytes = 0;
    };
    DeferredUpload _deferredUpload;
    bool _deferUpload = false;
    void flushDeferredUpload(osg::GLExtensions* g, bool* changed);
    // External tile load priority (see setTileLoadPriority).
    std::vector<float> _tileLoadPriority;
    std::vector<uint32_t> _tileLoadOrder; // scheduler order, highest priority first
    uint64_t _tileLoadPriorityVersion = UINT64_MAX;
    uint64_t _tileLoadOrderVersion = UINT64_MAX;

public:
    struct GeometryResidencyManager {
        bool resident = true;
        size_t bytes = 0;
        uint64_t loads = 0;
        uint64_t evictions = 0;
        // Per-frame counters (reset by ensureGeometryForActive): the viewer
        // reports them once a second so slab thrash is visible.
        uint32_t loadsThisFrame = 0;
        uint32_t evictionsThisFrame = 0;
        // Items visited by the activation scan this frame: geometry chunks
        // (precomputed tile mapping) or instances (legacy fallback).
        uint32_t scanItemsThisFrame = 0;
        // Chunked slab residency (real VRAM-bounded when enabled).
        bool chunked = false;
        uint32_t chunkGeom = 64; // geometries per chunk
        uint32_t chunkCount = 0;
        uint32_t slotCount = 0;
        // Per-frame chunk load cap (0 = unlimited). Set from the shared
        // BudgetController IO allowance; unloaded chunks fall back to the
        // shader's missing-chunk path until a later frame loads them.
        uint32_t maxLoadsPerFrame = 0;
        // Scheduler priority per chunk (max over the active tiles referencing
        // it), refreshed by ensureGeometryForActive. The LRU victim search
        // evicts the lowest-priority chunk first, so a capped slab keeps the
        // geometry the user is looking at.
        std::vector<float> chunkPriority;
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
    // Instance-load order cache: the priority sort of the active tiles costs
    // ~1.3 ms at 77.5k tiles and its inputs (activation set, Hi-Z mask,
    // scheduler priority, eye) are static while the camera rests. Reused
    // only when all four inputs are byte-identical to the last sort.
    std::vector<uint32_t> _instSortOrder;
    std::vector<uint8_t> _instSortActivation;
    std::vector<uint8_t> _instSortMask;
    std::vector<float> _instSortPriority;
    float _instSortEye[3] = {1e30f, 1e30f, 1e30f};
    bool _instSortValid = false;
    std::vector<GeometryRecord> _geomRecordsOrig;
    // Per-tile unique geometry chunk ids, precomputed once by
    // configureGeometrySlab. ensureGeometryForActive then costs
    // O(active tiles x chunks per tile) instead of O(active instances).
    std::vector<std::vector<uint32_t>> _tileChunks;
    // Per-tile unique texture table entries, built lazily once. The texture
    // LRU touch pass then visits O(active tiles x textures per tile) instead
    // of scanning instances (bounded at 65k before).
    std::vector<std::vector<uint32_t>> _tileTextures;
    size_t _texScanItems = 0;
    const GeometryResidencyManager& geometryResidency() const { return _geomResidency; }
    bool ensureGeometryResident(osg::GLExtensions* g);
    void evictGeometryBuffers(osg::GLExtensions* g);
    void setGeometryBudgetMb(int mb) { _geomBudgetMb = mb; }
    // Shared IO allowance from BudgetController: per-frame geometry chunk
    // loads (0 = unlimited; only used when the geometry slab is enabled).
    void setGeometryMaxLoadsPerFrame(uint32_t n) { _geomResidency.maxLoadsPerFrame = n; }
    // Texture pool residency: cap the resident array layers (per-layer LRU
    // through the page table). 0 or >= textureCount = all resident. Driven by
    // the VRAM budget; clamped to at least one layer when textures exist.
    void setTexturePoolSlots(osg::GLExtensions* g, uint32_t slots);
    void configureGeometrySlab(uint32_t chunkGeomCount, uint32_t maxSlots);
    bool initGeometrySlab(osg::GLExtensions* g, uint32_t chunkGeomCount, uint32_t maxSlots);
    bool ensureGeometryChunkResident(osg::GLExtensions* g, uint32_t chunkIdx);
    uint32_t ensureGeometryForActive(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation);
    // Bytes one slab slot occupies (sized to the largest chunk). Budget-driven
    // slot counts must divide by this, not by the average chunk size, or the
    // slab allocates slots x max-chunk bytes and blows past the budget.
    // Includes the UV region when the model carries UVs.
    size_t geometrySlabSlotBytes() const;
    // Largest number of geometry chunks any single tile references. When the
    // slot count cannot hold even a fraction of one tile's working set the
    // slab thrashes (each load evicts what it just uploaded), so the budget
    // path skips the slab in that case.
    uint32_t geometryMaxChunksPerTile() const;
    // Undo configureGeometrySlab() before any slab buffer was allocated; the
    // full-size buffers are still intact, so rendering falls back to them.
    void cancelGeometrySlabConfig();
private:
    GeometryResidencyManager _geomResidency;
    // Immutable command template captured once when the slab is created.
    // patchCmdBuf used to read each command buffer back 3x per chunk load
    // (synchronous glGetBufferSubData on 9 buffers); now only the changed
    // baseVertex/firstIndex are rewritten from this CPU copy.
    std::vector<DrawElementsIndirectCommand> _slabCmdTemplate;
    std::vector<DrawElementsIndirectCommand> _slabPickCmdTemplate;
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



} // namespace gpu
