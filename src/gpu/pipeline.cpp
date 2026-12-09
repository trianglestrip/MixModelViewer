// windows.h first: wglGetProcAddress (see copyBufferSubData below) needs
// it, and putting it before the GL headers gives glcorearb.h the canonical
// Windows APIENTRY. NOMINMAX is also set globally in CMakeLists.txt; the
// guard keeps this translation unit safe when compiled outside the project.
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

namespace gpu {

namespace {

bool loadFile(const std::string& path, std::string* out)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
    {
        if (out) *out = "cannot open shader: " + path;
        return false;
    }
    out->assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    return true;
}

// Locates a shader file without relying on the current working directory.
//
// The shaders are copied next to the executable at build time, so the baked
// build directory is the normal location. The source tree is kept as a
// fallback so the viewer also runs straight from a checkout.
std::string resolveShaderPath(const char* fileName)
{
    std::vector<std::string> candidates;
#ifdef FVM_SHADER_DIR
    candidates.emplace_back(std::string(FVM_SHADER_DIR) + "/" + fileName);
#endif
#ifdef FVM_EXE_DIR
    candidates.emplace_back(std::string(FVM_EXE_DIR) + "/shaders/" + fileName);
#endif
    candidates.emplace_back(std::string("shaders/") + fileName);

    for (const std::string& path : candidates)
    {
        std::ifstream probe(path, std::ios::binary);
        if (probe) return path;
    }
    return candidates.front();
}

int uniformLocation(osg::GLExtensions* g, unsigned int program, const char* name)
{
    return g->glGetUniformLocation(program, name);
}

// Column-major matrix product: out = a * b.
void multiply4(const float a[16], const float b[16], float out[16])
{
    for (int c = 0; c < 4; ++c)
    {
        for (int r = 0; r < 4; ++r)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = sum;
        }
    }
}

// Builds the view-projection that renders a single window pixel.
//
// The pixel under the cursor covers 2/W x 2/H of the NDC range. Scaling the
// clip-space x/y by (W, H) and shifting the origin onto the pixel center
// makes that one pixel cover the whole viewport, so the pick pass can render
// into a 1x1 target instead of a full-size id buffer. The z/w components are
// left untouched, so the depth values are identical to the main pass.
void makePickViewProj(const float viewProj[16], float ndcX, float ndcY,
                      float out[16])
{
    // Skew the projection so the NDC point under the cursor maps to the
    // centre of the 1x1 pick target. The viewer converts the cursor pixel to
    // NDC (viewer_math cursorNdc), so this stays a pure gpu-layer operation.
    const float zoom[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -ndcX, -ndcY, 0.0f, 1.0f
    };
    multiply4(zoom, viewProj, out);
}

// True when the world-space box is entirely inside all six frustum planes
// (p-vertex test, same semantics as the tile shader). When it holds, the
// tile pass would mark every tile visible, so it is skipped entirely.
bool boxInFrustum(const float frustum[24], const float boxMin[3], const float boxMax[3])
{
    for (int f = 0; f < 6; ++f)
    {
        const float* plane = frustum + f * 4;
        const float px = plane[0] >= 0.0f ? boxMax[0] : boxMin[0];
        const float py = plane[1] >= 0.0f ? boxMax[1] : boxMin[1];
        const float pz = plane[2] >= 0.0f ? boxMax[2] : boxMin[2];
        if (plane[0] * px + plane[1] * py + plane[2] * pz + plane[3] < 0.0f)
            return false;
    }
    return true;
}

// OSG 3.6.5's GLExtensions does not expose glCopyBufferSubData, but the
// tile-mask staging ring needs a GPU-side snapshot copy (a glGetBufferSubData
// on the live buffer would stall on the in-flight compute dispatches). The
// core GL 3.1 entry point is resolved through WGL once per process; the
// resolution is lazy because wglGetProcAddress needs a current GL context,
// which render() guarantees. A null result simply disables the readback.
PFNGLCOPYBUFFERSUBDATAPROC copyBufferSubData()
{
    static PFNGLCOPYBUFFERSUBDATAPROC fn = reinterpret_cast<PFNGLCOPYBUFFERSUBDATAPROC>(
        wglGetProcAddress("glCopyBufferSubData"));
    return fn;
}

} // namespace

Pipeline::Pipeline(const fvm::Model& model) : _model(model) {}

Pipeline::~Pipeline() = default;

Pipeline::SharedPrograms& Pipeline::sharedPrograms()
{
    static SharedPrograms s;
    return s;
}

bool Pipeline::warmupShaders(osg::GLExtensions* g, std::string* error)
{
    return compileSharedPrograms(g, error);
}

bool Pipeline::compileSharedPrograms(osg::GLExtensions* g, std::string* error)
{
    SharedPrograms& s = sharedPrograms();
    if (s.ready) return true;

    std::string source;
    auto load = [&](const char* name) -> bool {
        if (loadFile(resolveShaderPath(name), &source)) return true;
        if (error) *error = std::string(name) + " not found";
        return false;
    };
    auto compile = [&](GLenum type, const char* name, unsigned int* out) -> bool {
        if (!load(name)) return false;
        if (compileShader(g, type, source.c_str(), out, error)) return true;
        if (error) *error = std::string(name) + " compile: " + *error;
        return false;
    };
    auto compute = [&](const char* name, unsigned int* out) -> bool {
        if (!compile(GL_COMPUTE_SHADER, name, out)) return false;
        if (linkComputeProgram(g, *out, out, error)) return true;
        if (error && error->empty()) *error = std::string(name) + " link failed";
        return false;
    };
    auto draw = [&](unsigned int vert, const char* fragName, unsigned int* out) -> bool {
        unsigned int frag = 0;
        if (!compile(GL_FRAGMENT_SHADER, fragName, &frag)) return false;
        if (linkProgram(g, vert, frag, out, error)) return true;
        if (error && error->empty()) *error = std::string(fragName) + " link failed";
        return false;
    };

    if (!compute("reset.comp.glsl", &s.reset)) return false;
    if (!compute("tile_cull.comp.glsl", &s.tileCull)) return false;
    if (!compute("cull.comp.glsl", &s.cull)) return false;
    if (!compute("gather.comp.glsl", &s.gather)) return false;

    unsigned int vertShader = 0;
    if (!compile(GL_VERTEX_SHADER, "instance.vert.glsl", &vertShader)) return false;
    if (!draw(vertShader, "instance.frag.glsl", &s.draw)) return false;
    if (!draw(vertShader, "pick.frag.glsl", &s.pick)) return false;

    // --- Hi-Z programs ---------------------------------------------------
    if (!compute("hiz_init.comp.glsl", &s.hizInit)) return false;
    if (!compute("hiz_reduce.comp.glsl", &s.hizReduce)) return false;
    if (!compute("hiz_test.comp.glsl", &s.hizTest)) return false;

    // --- SSAO programs ---------------------------------------------------
    if (!compute("ssao.comp.glsl", &s.ssao)) return false;
    unsigned int ssaoVert = 0;
    if (!compile(GL_VERTEX_SHADER, "ssao_quad.vert.glsl", &ssaoVert)) return false;
    if (!draw(ssaoVert, "ssao_quad.frag.glsl", &s.ssaoQuad)) return false;
    if (!draw(ssaoVert, "taa.frag.glsl", &s.taa)) return false;

    s.uHizDepth = uniformLocation(g, s.hizInit, "uDepth");
    s.uHizOut = uniformLocation(g, s.hizInit, "uOut");
    s.uHizSize = uniformLocation(g, s.hizInit, "uSize");
    s.uHizSrc = uniformLocation(g, s.hizReduce, "uSrc");
    s.uHizSrcSize = uniformLocation(g, s.hizReduce, "uSrcSize");
    s.uHizDst = uniformLocation(g, s.hizReduce, "uDst");
    s.uHizViewProj = uniformLocation(g, s.hizTest, "uViewProj");
    s.uHizFrustum = uniformLocation(g, s.hizTest, "uFrustum");
    s.uHizDisableFrustum = uniformLocation(g, s.hizTest, "uDisableFrustum");
    s.uHizLevels = uniformLocation(g, s.hizTest, "uLevels");
    s.uHizFullSize = uniformLocation(g, s.hizTest, "uFullSize");
    s.uHizSamplers = uniformLocation(g, s.hizTest, "uHiz[0]");
    s.uHizHasProxies = uniformLocation(g, s.hizTest, "uHasProxies");

    s.uSsaoDepth = uniformLocation(g, s.ssao, "uDepth");
    s.uSsaoNormal = uniformLocation(g, s.ssao, "uNormal");
    s.uSsaoInvViewProj = uniformLocation(g, s.ssao, "uInvViewProj");
    s.uSsaoSize = uniformLocation(g, s.ssao, "uSize");
    s.uSsaoCameraPos = uniformLocation(g, s.ssao, "uCameraPos");
    s.uSsaoRadius = uniformLocation(g, s.ssao, "uRadius");
    s.uSsaoIntensity = uniformLocation(g, s.ssao, "uIntensity");
    s.uSsaoPixelScale = uniformLocation(g, s.ssao, "uPixelScale");
    s.uSsaoUseNormalTex = uniformLocation(g, s.ssao, "uUseNormalTex");
    s.uSsaoAo = uniformLocation(g, s.ssaoQuad, "uAo");
    s.uTaaCurrent = uniformLocation(g, s.taa, "uCurrent");
    s.uTaaHistory = uniformLocation(g, s.taa, "uHistory");
    s.uTaaVelocity = uniformLocation(g, s.taa, "uVelocity");
    s.uTaaHasHistory = uniformLocation(g, s.taa, "uHasHistory");
    s.uTaaTexel = uniformLocation(g, s.taa, "uTexel");
    s.uTaaJitterUv = uniformLocation(g, s.taa, "uJitterUv");
    s.uTaaPrevJitterUv = uniformLocation(g, s.taa, "uPrevJitterUv");

    s.uViewProjCull = uniformLocation(g, s.cull, "uViewProj");
    s.uFrustum = uniformLocation(g, s.cull, "uFrustum");
    s.uDisableFrustum = uniformLocation(g, s.cull, "uDisableFrustum");
    s.uActiveTiles = uniformLocation(g, s.cull, "uActiveTileCount");
    // uTileActivation is now an SSBO (binding 8), not a uniform array.
    s.uFrustumTile = uniformLocation(g, s.tileCull, "uFrustum");
    s.uDisableFrustumTile = uniformLocation(g, s.tileCull, "uDisableFrustum");
    s.uHasTiles = uniformLocation(g, s.cull, "uHasTiles");
    s.uAllVisible = uniformLocation(g, s.cull, "uAllVisible");
    s.uRetestOccluded = uniformLocation(g, s.cull, "uRetestOccluded");
    s.uCommandBase = uniformLocation(g, s.cull, "uCommandBase");
    s.uCountBase = uniformLocation(g, s.cull, "uCountBase");
    s.uRescuePass = uniformLocation(g, s.cull, "uRescuePass");
    s.uGroupsPerTile = uniformLocation(g, s.cull, "uGroupsPerTile");
    s.uTileCount = uniformLocation(g, s.cull, "uTileCount");
    s.uTileSize = uniformLocation(g, s.cull, "uTileSize");
    s.uInstanceCount = uniformLocation(g, s.cull, "uInstanceCount");
    s.uViewProjDraw = uniformLocation(g, s.draw, "uViewProj");
    s.uPrevViewProjDraw = uniformLocation(g, s.draw, "uPrevViewProj");
    s.uChunkSizeDraw = uniformLocation(g, s.draw, "uChunkSize");
    s.uChunkCountDraw = uniformLocation(g, s.draw, "uChunkCount");
    s.uChunkSizeCull = uniformLocation(g, s.cull, "uChunkSize");
    s.uChunkCountCull = uniformLocation(g, s.cull, "uChunkCount");
    s.uInstancesRefCull = uniformLocation(g, s.cull, "uInstancePtr");
    s.uPageTableRefCull = uniformLocation(g, s.cull, "uPageTablePtr");
    s.uUseBindlessCull = uniformLocation(g, s.cull, "uUseBindlessBuffers");
    s.uInstancesRefDraw = uniformLocation(g, s.draw, "uInstancePtr");
    s.uPageTableRefDraw = uniformLocation(g, s.draw, "uPageTablePtr");
    s.uUseBindlessDraw = uniformLocation(g, s.draw, "uUseBindlessBuffers");
    s.uViewProjPick = uniformLocation(g, s.pick, "uViewProj");
    s.uGatherChunkSize = uniformLocation(g, s.gather, "uChunkSize");
    s.uGatherChunkCount = uniformLocation(g, s.gather, "uChunkCount");
    s.uGatherInstanceCount = uniformLocation(g, s.gather, "uInstanceCount");
    s.uGatherInstancesRef = uniformLocation(g, s.gather, "uInstancePtr");
    s.uGatherPageTableRef = uniformLocation(g, s.gather, "uPageTablePtr");
    s.uGatherUseBindless = uniformLocation(g, s.gather, "uUseBindlessBuffers");
    s.uGatherRescueCountBase = uniformLocation(g, s.gather, "uRescueCountBase");
    s.uUseInstanceAttributesDraw = uniformLocation(g, s.draw, "uUseInstanceAttributes");
    s.uUseInstanceAttributesPick = uniformLocation(g, s.pick, "uUseInstanceAttributes");
    s.uCameraPos = uniformLocation(g, s.draw, "uCameraPos");
    s.uHasColors = uniformLocation(g, s.draw, "uHasColors");
    s.uHasColorsPick = uniformLocation(g, s.pick, "uHasColors");
    s.uHasMaterials = uniformLocation(g, s.draw, "uHasMaterials");
    s.uHasMaterialsPick = uniformLocation(g, s.pick, "uHasMaterials");
    s.uHasTriColors = uniformLocation(g, s.draw, "uHasTriColors");
    s.uHasTriColorsPick = uniformLocation(g, s.pick, "uHasTriColors");
    s.uTextures0 = uniformLocation(g, s.draw, "uTextures0");
    s.uTextures1 = uniformLocation(g, s.draw, "uTextures1");
    s.uHasTextures = uniformLocation(g, s.draw, "uHasTextures");
    s.uLodPx = uniformLocation(g, s.cull, "uLodPx");
    s.uPixelScale = uniformLocation(g, s.cull, "uPixelScale");
    s.uCameraPosCull = uniformLocation(g, s.cull, "uCameraPos");
    s.uProxyCmdIndex = uniformLocation(g, s.cull, "uProxyCmdIndex");
    s.uProxyDraw = uniformLocation(g, s.draw, "uProxyDraw");
    s.uProxyDrawPick = uniformLocation(g, s.pick, "uProxyDraw");
    s.uEdgeCmdBase = uniformLocation(g, s.cull, "uEdgeCmdBase");
    s.uEdgeMode = uniformLocation(g, s.draw, "uEdgeMode");
    s.uMono = uniformLocation(g, s.draw, "uMono");
    s.uMonoAlbedo = uniformLocation(g, s.draw, "uMonoAlbedo");
    s.uLightDir = uniformLocation(g, s.draw, "uLightDir");
    s.uLightIntensity = uniformLocation(g, s.draw, "uLightIntensity");
    s.uIsolate = uniformLocation(g, s.cull, "uIsolate");
    s.uRoughness = uniformLocation(g, s.draw, "uRoughness");
    s.uMetalness = uniformLocation(g, s.draw, "uMetalness");
    s.ready = true;
    return true;
}

static void makeBufferResidentIfSupported(bool supported, GLuint buffer, uint64_t* outAddr);
static void makeBufferNonResidentIfSupported(bool supported, GLuint buffer);
bool Pipeline::initialize(osg::GLExtensions* g, std::string* error)
{
    if (_initialized) return true;

    // Bindless is optional: the shaders fall back to the page-table SSBO when
    // NV_shader_buffer_load is absent (e.g. Intel iGPUs used for local tests).
    {
        GLint nExt = 0;
        ::glGetIntegerv(GL_NUM_EXTENSIONS, &nExt);
        using GetStringiProc = const GLubyte* (APIENTRY *)(GLenum, GLuint);
        auto getStringi = reinterpret_cast<GetStringiProc>(wglGetProcAddress("glGetStringi"));
        bool bindlessTexOk = false;
        bool bindlessBufOk = false;
        if (getStringi) {
            for (GLint i = 0; i < nExt; ++i) {
                const char* ext = reinterpret_cast<const char*>(getStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
                if (!ext) continue;
                if (std::strcmp(ext, "GL_ARB_bindless_texture") == 0) bindlessTexOk = true;
                if (std::strcmp(ext, "GL_NV_shader_buffer_load") == 0) bindlessBufOk = true;
            }
        }
        _bindlessBufferSupported = bindlessTexOk && bindlessBufOk;
        std::fprintf(stderr, "[bindless] texture=%s buffer=%s (fallback: page-table SSBO)\n",
                     bindlessTexOk ? "on" : "off", bindlessBufOk ? "on" : "off");
    }

    if (!upload(g, _model, &_buffers, error))
    {
        if (error && error->empty()) *error = "GPU buffer upload failed";
        return false;
    }

    _instSrc = _model.instanceData();
    _instSrcCount = static_cast<uint32_t>(_model.instanceCount());
    _tileSrc = _model.tileData();
    _tileSrcCount = static_cast<uint32_t>(_model.tileCount());
    _instResidency = InstanceResidencyManager{};
    _instResidency.chunkSize = _buffers.chunkSize ? _buffers.chunkSize : 65536u;
    _instResidency.chunkCount = _buffers.chunkCount;
    _instResidency.slotCount = _buffers.residentSlots ? _buffers.residentSlots : _buffers.chunkCount;
    _instResidency.slotOfChunk.assign(_instResidency.chunkCount, -1);
    _instResidency.chunkOfSlot.assign(_instResidency.slotCount, -1);
    for (uint32_t i = 0; i < _instResidency.chunkCount && i < _instResidency.slotCount; ++i) {
        _instResidency.slotOfChunk[i] = static_cast<int32_t>(i);
        _instResidency.chunkOfSlot[i] = static_cast<int32_t>(i);
    }
    _instResidency.lastUse.assign(_instResidency.chunkCount, 0);

    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo, &_instanceBufferAddr);
    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.pageTableSsbo, &_pageTableBufferAddr);
    if (_bindlessBufferSupported) {
        std::fprintf(stderr, "[bindless] instanceBufAddr=0x%llx pageTableBufAddr=0x%llx\n",
            (unsigned long long)_instanceBufferAddr, (unsigned long long)_pageTableBufferAddr);
    }

    _geomResidency.resident = true;
    _geomResidency.bytes = (size_t)_model.positionBytes() + (size_t)_model.normalBytes() + (size_t)_model.indexBytes() + (size_t)_model.edgeBytes();
    _geomResidency.loads = 1;
    _geomResidency.evictions = 0;

    // Programs are model-independent: compile once per process, then reuse.
    // Doing this on every HUD model switch added ~27 ms of shader compilation
    // to the frame loop and made the window appear frozen.
    if (!compileSharedPrograms(g, error)) return false;
    {
        const SharedPrograms& s = sharedPrograms();
        _resetProgram = s.reset;
        _tileCullProgram = s.tileCull;
        _cullProgram = s.cull;
        _gatherProgram = s.gather;
        _drawProgram = s.draw;
        _pickProgram = s.pick;
        _uViewProjCull = s.uViewProjCull;
        _uFrustum = s.uFrustum;
        _uDisableFrustum = s.uDisableFrustum;
        _uActiveTiles = s.uActiveTiles;
        _uFrustumTile = s.uFrustumTile;
        _uDisableFrustumTile = s.uDisableFrustumTile;
        _uHasTiles = s.uHasTiles;
        _uAllVisible = s.uAllVisible;
        _uRetestOccluded = s.uRetestOccluded;
        _uCommandBase = s.uCommandBase;
        _uCountBase = s.uCountBase;
        _uRescuePass = s.uRescuePass;
        _uGroupsPerTile = s.uGroupsPerTile;
        _uTileCount = s.uTileCount;
        _uTileSize = s.uTileSize;
        _uInstanceCount = s.uInstanceCount;
        _uViewProjDraw = s.uViewProjDraw;
        _uPrevViewProj = s.uPrevViewProjDraw;
        _uChunkSizeCull = s.uChunkSizeCull;
        _uChunkCountCull = s.uChunkCountCull;
        _uChunkSizeDraw = s.uChunkSizeDraw;
        _uChunkCountDraw = s.uChunkCountDraw;
        _uInstancesRefCull = s.uInstancesRefCull;
        _uPageTableRefCull = s.uPageTableRefCull;
        _uUseBindlessCull = s.uUseBindlessCull;
        _uInstancesRefDraw = s.uInstancesRefDraw;
        _uPageTableRefDraw = s.uPageTableRefDraw;
        _uUseBindlessDraw = s.uUseBindlessDraw;
        _uGatherChunkSize = s.uGatherChunkSize;
        _uGatherChunkCount = s.uGatherChunkCount;
        _uGatherInstanceCount = s.uGatherInstanceCount;
        _uGatherInstancesRef = s.uGatherInstancesRef;
        _uGatherPageTableRef = s.uGatherPageTableRef;
        _uGatherUseBindless = s.uGatherUseBindless;
        _uGatherRescueCountBase = s.uGatherRescueCountBase;
        _uUseInstanceAttributesDraw = s.uUseInstanceAttributesDraw;
        _uUseInstanceAttributesPick = s.uUseInstanceAttributesPick;
        _uViewProjPick = s.uViewProjPick;
        _uCameraPos = s.uCameraPos;
        _uHasColors = s.uHasColors;
        _uRoughness = s.uRoughness;
        _uMetalness = s.uMetalness;
        _uHasColorsPick = s.uHasColorsPick;
        _uHasMaterials = s.uHasMaterials;
        _uHasMaterialsPick = s.uHasMaterialsPick;
        _uHasTriColors = s.uHasTriColors;
        _uHasTriColorsPick = s.uHasTriColorsPick;
        _uTextures = s.uTextures0;
        _uTextures1 = s.uTextures1;
        _uHasTextures = s.uHasTextures;
        _uProxyDraw = s.uProxyDraw;
        _uProxyDrawPick = s.uProxyDrawPick;
        _uEdgeCmdBase = s.uEdgeCmdBase;
        _uEdgeMode = s.uEdgeMode;
        _uMono = s.uMono;
        _uMonoAlbedo = s.uMonoAlbedo;
        _uLightDir = s.uLightDir;
        _uLightIntensity = s.uLightIntensity;
        _uIsolate = s.uIsolate;
    }

    _ringCounts.assign(std::max<size_t>(1, _buffers.geometryCount), 0);

    // Staging ring for the tile-visibility readback (scheduler ordering
    // hint, PARITY_ROADMAP 8.2 P0). One slot per ring generation: render()
    // copies tileVisible into the next slot every frame, so a poll can read
    // a completed frame's mask while newer cull passes are still in flight.
    if (_buffers.tileCount > 0 && _buffers.tileVisibleSsbo != 0 &&
        g->glGenBuffers && g->glBindBuffer && g->glBufferData)
    {
        const GLsizeiptr slotBytes = static_cast<GLsizeiptr>(
            std::max<size_t>(_buffers.tileCount, 1) * sizeof(uint32_t));
        for (int i = 0; i < UploadedBuffers::kFrameRingSlots; ++i)
        {
            g->glGenBuffers(1, &_tileMaskReadSsbo[i]);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, _tileMaskReadSsbo[i]);
            g->glBufferData(GL_COPY_WRITE_BUFFER, slotBytes, nullptr, GL_STREAM_READ);
            _tileMaskFence[i] = nullptr;
            _tileMaskConsumed[i] = true; // nothing written yet
        }
        g->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
        _tileMaskSlot = 0;
        _tileMaskValid = true;
        // Keep the exact-bytes accounting honest: the staging ring is owned
        // here, not by UploadedBuffers, so add it after upload().
        _buffers.glBufferBytes += static_cast<uint64_t>(slotBytes) *
                                  UploadedBuffers::kFrameRingSlots;
    }

    // Union of the tile AABBs: the CPU-side "everything is visible" test.
    if (_buffers.tileCount > 0 && _model.tileData())
    {
        const fvm::TileRecord* tiles = _model.tileData();
        _sceneMin[0] = _sceneMin[1] = _sceneMin[2] = 1e30f;
        _sceneMax[0] = _sceneMax[1] = _sceneMax[2] = -1e30f;
        for (size_t t = 0; t < _buffers.tileCount; ++t)
        {
            for (int c = 0; c < 3; ++c)
            {
                _sceneMin[c] = std::min(_sceneMin[c], tiles[t].minAabb[c]);
                _sceneMax[c] = std::max(_sceneMax[c], tiles[t].maxAabb[c]);
            }
        }
        _sceneBoxValid = true;
    }

    if (g->glGenQueries && g->glBeginQuery && g->glEndQuery &&
        g->glGetQueryObjectui64v && g->glGetQueryObjectuiv && g->glQueryCounter)
    {
        g->glGenQueries(kTimerSlots, _timerQuery);
        g->glGenQueries(kTimerSlots, _drawQuery);
        g->glGenQueries(kTimerSlots, _tsA);
        g->glGenQueries(kTimerSlots, _tsB);
        for (int i = 0; i < kTimerSlots; ++i)
        {
            _cullQueryConsumed[i] = false;
            _drawQueryConsumed[i] = false;
        }
        _timerActive = true;
    }

    // Residency metadata (deferred upload, on-demand).
    _geomRes.assign(_buffers.geometryCount, {});
    _geomRecordsCpu.assign(_buffers.geometryCount, {});
    _geomCommandsCpu.assign(_buffers.geometryCount, {});
    _edgeCommandsCpu.assign(_buffers.geometryCount + 1, {});
    _geomResidentBytes = 0;
    _residency = {};
    for (size_t gi = 0; gi < _model.geometryCount(); ++gi)
    {
        const fvm::GeometryView geom = _model.geometry(gi);
        GeometryRecord rec{};
        rec.firstIndex = static_cast<uint32_t>(geom.indices - _model.indicesBase());
        rec.count = static_cast<uint32_t>(geom.indexCount);
        rec.baseVertex = static_cast<uint32_t>(geom.positions - _model.positionsBase()) / 3;
        for (int c = 0; c < 3; ++c) { rec.min[c] = geom.min[c]; rec.extent[c] = geom.extent[c]; }
        _geomRecordsCpu[gi] = rec;
        DrawElementsIndirectCommand cmd{};
        cmd.count = static_cast<uint32_t>(geom.indexCount);
        cmd.instanceCount = 0;
        cmd.firstIndex = rec.firstIndex;
        cmd.baseVertex = rec.baseVertex;
        cmd.baseInstance = static_cast<uint32_t>(gi);
        _geomCommandsCpu[gi] = cmd;
        DrawElementsIndirectCommand ec{};
        ec.instanceCount = 0; ec.baseVertex = rec.baseVertex; ec.baseInstance = static_cast<uint32_t>(gi);
        _edgeCommandsCpu[gi] = ec;
        _geomRes[gi].resident = false;
        _geomRes[gi].totalBytes = geom.positionCount * 3 * sizeof(int16_t)
                                + geom.normalCount * 2 * sizeof(int8_t)
                                + geom.indexCount * sizeof(uint32_t);
    }
    _tileRes.assign(std::max<size_t>(1, _buffers.tileCount), {});
    _tileGeomRefs.assign(_tileRes.size(), {});
    if (_model.tileCount() > 0 && _model.tileData() && _model.instanceData())
    {
        for (size_t t = 0; t < _model.tileCount(); ++t)
        {
            const fvm::TileRecord& tr = _model.tileData()[t];
            std::vector<uint8_t> seen(_buffers.geometryCount, 0);
            for (uint32_t i = 0; i < tr.instanceCount; ++i)
            {
                const size_t idx = (size_t)tr.instanceOffset + i;
                if (idx >= _model.instanceCount()) break;
                const uint32_t gid = _model.instanceData()[idx].geometryId;
                if (gid < seen.size() && !seen[gid]) { seen[gid] = 1; _tileGeomRefs[t].push_back(gid); }
            }
            _tileRes[t].resident = false;
        }
    }
    _residency.residentGeometries = 0;
    _residency.residentGeometryBytes = 0;
    _geomResidentBytes = 0;
    _residencyInitialized = true;

    // The upload is eager (deferGeometry=false), so every command already
    // carries its real count/firstIndex; do not zero the commands here or the
    // main draw would issue empty MDI calls. Residency reloads patch them
    // back when a geometry is re-uploaded.
    _initialized = true;
    return true;
}

void Pipeline::release(osg::GLExtensions* g)
{
    if (!_initialized) return;
    for (osg::GLsync& fence : _ringFence)
    {
        if (fence) g->glDeleteSync(fence);
        fence = nullptr;
    }
    for (osg::GLsync& fence : _tileMaskFence)
    {
        if (fence) g->glDeleteSync(fence);
        fence = nullptr;
    }
    {
        using DeleteSyncProc = void(APIENTRY*)(void*);
        static auto deleteSync = reinterpret_cast<DeleteSyncProc>(wglGetProcAddress("glDeleteSync"));
        for (int i=0;i<2;++i) {
            if (_uploadFence[i] && deleteSync) deleteSync(_uploadFence[i]);
            _uploadFence[i] = nullptr;
            if (_uploadPboPtr[i] && _uploadPbo[i]) { g->glBindBuffer(0x8F36u, _uploadPbo[i]); g->glUnmapBuffer(0x8F36u); g->glBindBuffer(0x8F36u,0); }
            _uploadPboPtr[i] = nullptr; _uploadPboBytes[i] = 0;
            if (_uploadPbo[i]) { g->glDeleteBuffers(1, &_uploadPbo[i]); _uploadPbo[i] = 0; }
        }
        _instUploadQueue.clear();
        _visibleOverrides.clear();
    }
    if (_retestListSsbo) { g->glDeleteBuffers(1, &_retestListSsbo); _retestListSsbo = 0; _retestListCapacity = 0; }
    if (_hizRetestBuildProgram) { g->glDeleteProgram(_hizRetestBuildProgram); _hizRetestBuildProgram = 0; }
    for (unsigned int& buf : _tileMaskReadSsbo)
    {
        if (buf) g->glDeleteBuffers(1, &buf);
        buf = 0;
    }
    _tileMaskValid = false;
    for (unsigned int& q : _timerQuery)
    {
        if (q) g->glDeleteQueries(1, &q);
        q = 0;
    }
    for (unsigned int& q : _drawQuery)
    {
        if (q) g->glDeleteQueries(1, &q);
        q = 0;
    }
    for (unsigned int& q : _tsA)
    {
        if (q) g->glDeleteQueries(1, &q);
        q = 0;
    }
    for (unsigned int& q : _tsB)
    {
        if (q) g->glDeleteQueries(1, &q);
        q = 0;
    }
    for (int i = 0; i < kTimerSlots; ++i)
    {
        _cullQueryConsumed[i] = false;
        _drawQueryConsumed[i] = false;
    }
    _timerActive = false;
    destroyHiZ(g);
    destroyRenderTargets(g);
    // Release bindless residency before UploadedBuffers::destroy() deletes
    // the backing GL objects; leaving them resident can keep stale GPU
    // addresses in the driver after deletion.
    makeBufferNonResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo);
    makeBufferNonResidentIfSupported(_bindlessBufferSupported, _buffers.pageTableSsbo);
    _instanceBufferAddr = 0;
    _pageTableBufferAddr = 0;
    // Programs are shared across Pipeline instances (see sharedPrograms())
    // and stay alive for the process lifetime - do not delete them here.
    _buffers.destroy(g);
    _initialized = false;
}

void Pipeline::resetSlot(osg::GLExtensions* g, unsigned int countBuffer, unsigned int commandBuffer)
{
    g->glUseProgram(_resetProgram);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, commandBuffer);
    // Always bound (at least one entry exists) so the reset shader never
    // touches an unbound SSBO.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.tileVisibleSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.lodCountSsbo);
    // Shared proxy list count (interaction LOD degrade): cleared here so
    // the next cull pass starts from an empty list. The buffer is shared
    // across ring slots - safe because reset/cull/draw of consecutive
    // frames execute strictly in command-stream order.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
    // One thread per command or per tile, whichever array is larger. The
    // command array holds two entries MORE than the count array per geometry
    // (the edge command and the trailing proxy command), so the dispatch must
    // cover commandCount() for instanceCount to be cleared every frame - a
    // legacy file (tileCount 0) would otherwise keep accumulating it.
    const size_t resetItems = std::max(_buffers.commandCount(), _buffers.tileCount);
    const uint32_t groups = (static_cast<uint32_t>(std::max<size_t>(resetItems, 1)) + 63) / 64;
    if (groups > 0) g->glDispatchCompute(groups, 1, 1);
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

void Pipeline::cull(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const std::vector<uint8_t>& tileActivation,
                    unsigned int countBuffer, unsigned int commandBuffer,
                    bool allowProxy, bool rescue)
{
    // --- Phase 1: tile-level frustum test -----------------------------------
    // Skipped when the whole scene box is inside the frustum (or frustum
    // culling is disabled): every tile would pass, so the dispatch, the
    // barrier and the phase-2 tileVisible loads are pure overhead.
    bool allVisible = !_frustumCulling;
    if (!allVisible && _sceneBoxValid &&
        boxInFrustum(frustum, _sceneMin, _sceneMax))
    {
        allVisible = true;
    }
    // The Hi-Z pyramid belongs to exactly one viewpoint. If the camera moved
    // since it was built, the tile test would cull geometry that is visible
    // now - and the hole would persist, because a tile sitting behind other
    // geometry does not change the depth buffer when it disappears. So the
    // pyramid is used only while the camera holds still; during navigation
    // the frustum-only tile pass runs instead.
    bool hizUsable = _hizEnabled && _hizReady && _buffers.tileCount > 0;
    if (hizUsable)
    {
        const float ex = _lastCameraPos[0] - _hizBuildEye[0];
        const float ey = _lastCameraPos[1] - _hizBuildEye[1];
        const float ez = _lastCameraPos[2] - _hizBuildEye[2];
        const bool eyeSame = _hizBuildEyeValid && (ex * ex + ey * ey + ez * ez) <= 1e-8f;
        if (eyeSame)
            ++_stats.hizUsedFrames;
        else
        {
            hizUsable = false;
            ++_stats.hizSkippedFrames;
        }
    }

    if (_hizEnabled && _hizReady && _buffers.tileCount > 0 && hizUsable)
    {
        // Phase 1.5: conservative tile test against the previous frame's
        // max-depth pyramid. Replaces the frustum-only tile pass; the
        // "whole scene inside the frustum" shortcut must not skip it, or
        // occlusion would silently turn off exactly when the camera is
        // inside the model.
        allVisible = false;
        const SharedPrograms& s = sharedPrograms();
        static const bool logHiZ = std::getenv("FVM_HIZ_DEBUG") != nullptr;
        static bool hizBranchLogged = false;
        if (logHiZ && !hizBranchLogged)
        {
            std::printf("[hiz] cull branch: program=%u levels=%d size=%dx%d samplerLoc=%d\n",
                        s.hizTest, _hizLevels, _hizW, _hizH, s.uHizSamplers);
            hizBranchLogged = true;
        }
        g->glUseProgram(s.hizTest);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.tileSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.tileVisibleSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.proxySsbo);
        if (s.uHizHasProxies >= 0)
            g->glUniform1ui(s.uHizHasProxies, _buffers.proxyCount > 0 ? 1u : 0u);
        if (s.uHizViewProj >= 0) g->glUniformMatrix4fv(s.uHizViewProj, 1, GL_FALSE, viewProj);
        if (s.uHizFrustum >= 0) g->glUniform4fv(s.uHizFrustum, 6, frustum);
        if (s.uHizDisableFrustum >= 0)
            g->glUniform1ui(s.uHizDisableFrustum, _frustumCulling ? 0u : 1u);
        if (s.uHizLevels >= 0) g->glUniform1i(s.uHizLevels, _hizLevels);
        if (s.uHizFullSize >= 0)
            g->glUniform2f(s.uHizFullSize, static_cast<float>(_hizW), static_cast<float>(_hizH));
        {
            using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
            using MakeResidentProc = void (APIENTRY *)(GLuint64);
            using UniformHandlevProc = void (APIENTRY *)(GLint, GLsizei, const GLuint64*);
            static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
            static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
            static auto uniformHandlev = reinterpret_cast<UniformHandlevProc>(wglGetProcAddress("glUniformHandleui64vARB"));
            if (getTexHandle && makeResident && uniformHandlev && s.uHizSamplers >= 0) {
                GLuint64 handles[8];
                for (int i = 0; i < 8; ++i) {
                    GLuint tex = (i < _hizLevels ? _hizTex[i] : _hizTex[0]);
                    handles[i] = getTexHandle(tex);
                    makeResident(handles[i]);
                }
                uniformHandlev(s.uHizSamplers, 8, handles);
            } else {
                for (int i = 0; i < 8; ++i) {
                    g->glActiveTexture(GL_TEXTURE0 + i);
                    ::glBindTexture(GL_TEXTURE_2D, i < _hizLevels ? _hizTex[i] : _hizTex[0]);
                    if (s.uHizSamplers >= 0) g->glUniform1i(s.uHizSamplers + i, i);
                }
            }
        }
        const uint32_t tileGroups = (static_cast<uint32_t>(_buffers.tileCount) + 63) / 64;
        g->glDispatchCompute(tileGroups, 1, 1);
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        g->glActiveTexture(GL_TEXTURE0);
    }
    else if (_buffers.tileCount > 0 && !allVisible)
    {
        g->glUseProgram(_tileCullProgram);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.tileSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.tileVisibleSsbo);
        if (_uFrustumTile >= 0) g->glUniform4fv(_uFrustumTile, 6, frustum);
        if (_uDisableFrustumTile >= 0)
            g->glUniform1ui(_uDisableFrustumTile, _frustumCulling ? 0u : 1u);

        const uint32_t tileGroups = (static_cast<uint32_t>(_buffers.tileCount) + 63) / 64;
        g->glDispatchCompute(tileGroups, 1, 1);
        // Phase 2 reads tileVisible, so make the flags visible to the next
        // compute dispatch.
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
    }

    // --- Phase 2: per-tile instance pass ------------------------------------
    if (_timerActive) g->glQueryCounter(_tsA[_tsSlot], GL_TIMESTAMP);
    g->glUseProgram(_cullProgram);

    // Bindless buffer (NV_shader_buffer_load): buffers resident + GPU addresses acquired (enabled/checked).
    // SSBO binding stays name-based for correctness (address-range/pointer paths not viable on this stack).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, commandBuffer);
    // Always bound: the shader branches on uHasTiles, but the bindings must
    // reference real buffers regardless of the file's tile table.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.tileSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, _buffers.tileVisibleSsbo);
    // Per-geometry AABB for the world-space instance bound (the frustum test
    // must not assume geometry is centred on the instance translation).
    // Binding 7: 5 is the tile table in this program (the draw program keeps
    // the geometry records at 5; binding points are per-program usage).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.tileActivationSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.lodCountSsbo);
    // Shared proxy list (binding 10): only written when uProxyCmdIndex is
    // enabled, always bound so the block is never unbound.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
    // Selection mask (binding 11): isolate mode gates the per-instance work
    // in this dispatch, so it must be bound here and in the draw pass.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, _buffers.selectionSsbo);
    {
        const SharedPrograms& sp = sharedPrograms();
        // Interaction LOD proxy: while armed this frame, uLodPx becomes the
        // proxy threshold (overriding the telemetry-only value) and
        // below-px instances are routed to the proxy list + the extra
        // command instead of their geometry's compact list. renderPick
        // passes allowProxy = false, so picking always sees full geometry.
        const bool proxyActive = allowProxy && lodProxyActive() && !rescue;
        if (sp.uLodPx >= 0)
            g->glUniform1f(sp.uLodPx, proxyActive ? _lodProxyPx : _lodPx);
        if (sp.uPixelScale >= 0) g->glUniform1f(sp.uPixelScale, _pixelScale);
        if (sp.uCameraPosCull >= 0)
            g->glUniform3fv(sp.uCameraPosCull, 1, _lastCameraPos);
        if (sp.uProxyCmdIndex >= 0)
            g->glUniform1ui(sp.uProxyCmdIndex,
                            proxyActive
                                ? static_cast<unsigned int>(_buffers.proxyCommandIndex())
                                : 0xFFFFFFFFu);
        // Feature edges: the cull pass fills the second command half only
        // while the edge pass will actually run (same frame decision).
        if (sp.uEdgeCmdBase >= 0)
            g->glUniform1ui(sp.uEdgeCmdBase,
                            (!rescue && _edgesEnabled && _buffers.hasEdges)
                                ? static_cast<unsigned int>(_buffers.geometryCount)
                                : 0xFFFFFFFFu);
        // Rescue pass: write into the rescue command/count segments. The
        // counts were seeded from the pass-1 counts, so compact-list slots
        // are only appended and the second MDI draws just those instances.
        if (sp.uCommandBase >= 0)
            g->glUniform1ui(sp.uCommandBase,
                            rescue ? static_cast<unsigned int>(_buffers.rescueTriangleCommandIndex())
                                   : 0u);
        if (sp.uCountBase >= 0)
            g->glUniform1ui(sp.uCountBase,
                            rescue ? static_cast<unsigned int>(_buffers.rescueCountIndex())
                                   : 0u);
        if (sp.uRescuePass >= 0)
            g->glUniform1ui(sp.uRescuePass, rescue ? 1u : 0u);
    }

    if (_uFrustum >= 0) g->glUniform4fv(_uFrustum, 6, frustum);
    if (_uDisableFrustum >= 0) g->glUniform1ui(_uDisableFrustum, _frustumCulling ? 0u : 1u);
    if (_uHasTiles >= 0) g->glUniform1ui(_uHasTiles, _buffers.tileCount > 0 ? 1u : 0u);
    const bool allVis = _cullRetestPass ? false : allVisible;
    if (_uAllVisible >= 0) g->glUniform1ui(_uAllVisible, allVis ? 1u : 0u);
    if (_uRetestOccluded >= 0) g->glUniform1ui(_uRetestOccluded, _cullRetestPass ? 1u : 0u);
    if (_uTileCount >= 0) g->glUniform1ui(_uTileCount, static_cast<uint32_t>(_buffers.tileCount));
    if (_uTileSize >= 0) g->glUniform1ui(_uTileSize, static_cast<uint32_t>(_buffers.tileSize));
    if (_uInstanceCount >= 0)
        g->glUniform1ui(_uInstanceCount, static_cast<uint32_t>(_buffers.instanceCount));
    const uint32_t activeTiles = static_cast<uint32_t>(tileActivation.size());
    if (_uActiveTiles >= 0) g->glUniform1ui(_uActiveTiles, activeTiles);
    if (_uGroupsPerTile >= 0)
    {
        const uint32_t groupsPerTile = static_cast<uint32_t>(
            (_buffers.tileSize + 127) / 128);
        g->glUniform1ui(_uGroupsPerTile, std::max<uint32_t>(groupsPerTile, 1u));
    }
    if (_uChunkSizeCull >= 0) g->glUniform1ui(_uChunkSizeCull, _buffers.chunkSize);
    if (_uChunkCountCull >= 0) g->glUniform1ui(_uChunkCountCull, _buffers.chunkCount);
    {
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 && _pageTableBufferAddr != 0 && u64
            && _uInstancesRefCull >= 0 && _uPageTableRefCull >= 0;
        if (_uUseBindlessCull >= 0) g->glUniform1ui(_uUseBindlessCull, use ? 1u : 0u);
        if (use) {
            u64(_uInstancesRefCull, (GLuint64)_instanceBufferAddr);
            u64(_uPageTableRefCull, (GLuint64)_pageTableBufferAddr);
        }
    }
    if (_uIsolate >= 0)
        g->glUniform1ui(_uIsolate, _isolate ? 1u : 0u);
    if (!tileActivation.empty())
    {
        // Activation flags go through an SSBO (binding 8) instead of a
        // 1024-element uniform array: NVIDIA's GLSL->HLSL translator caps
        // constant registers at 1024 and failed to link the compute program
        // on GeForce MX550 with C6020. The staging array lives on the
        // pipeline so the frame loop does not hit the allocator 100x/second.
        // Full mask: one entry per tile. The old 1024-entry cap left every
        // tile past 1024 ungated, so large models ignored progressive
        // streaming entirely.
        const size_t activationCount = std::max<size_t>(1, tileActivation.size());
        _tileUniform.assign(activationCount, 0);
        std::copy(tileActivation.begin(), tileActivation.end(), _tileUniform.begin());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.tileActivationSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(activationCount * sizeof(uint32_t)),
                           _tileUniform.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    if (_cullRetestPass && _retestListSsbo != 0 && _lastHizRetestCount > 0) {
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, _retestListSsbo);
        const uint32_t groupsPerTile = static_cast<uint32_t>(std::max<size_t>((_buffers.tileSize + 127) / 128, 1));
        g->glDispatchCompute(static_cast<uint32_t>(_lastHizRetestCount) * groupsPerTile, 1, 1);
    } else if (_buffers.tileCount > 0)
    {
        // Sub-chunked tile pass: tileCount * groupsPerTile workgroups, each
        // covering 128 instances of one tile. Workgroups of invisible tiles
        // exit before touching an instance.
        const uint32_t groupsPerTile = static_cast<uint32_t>(
            std::max<size_t>((_buffers.tileSize + 127) / 128, 1));
        g->glDispatchCompute(static_cast<uint32_t>(_buffers.tileCount) * groupsPerTile, 1, 1);
    }
    else
    {
        // Legacy files without a tile table: thread-per-instance as before.
        const uint32_t groups = (static_cast<uint32_t>(_buffers.instanceCount) + 127) / 128;
        g->glDispatchCompute(groups, 1, 1);
    }
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
    if (_timerActive)
    {
        g->glQueryCounter(_tsB[_tsSlot], GL_TIMESTAMP);
        _tsSlot = (_tsSlot + 1) % kTimerSlots;
    }
}

void Pipeline::gatherVisible(osg::GLExtensions* g, unsigned int countBuffer,
                             uint32_t rescueCountBase)
{
    if (!_gatherProgram || !_buffers.gatherSsbo || !_buffers.slotToGeomSsbo) return;
    g->glUseProgram(_gatherProgram);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, _buffers.slotToGeomSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.gatherSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    if (_uGatherChunkSize >= 0) g->glUniform1ui(_uGatherChunkSize, _buffers.chunkSize);
    if (_uGatherChunkCount >= 0) g->glUniform1ui(_uGatherChunkCount, _buffers.chunkCount);
    // Pass-1 gather has no rescue segment; the rescue re-gather passes G.
    if (_uGatherRescueCountBase >= 0)
        g->glUniform1ui(_uGatherRescueCountBase, rescueCountBase);
    if (_uGatherInstanceCount >= 0)
        g->glUniform1ui(_uGatherInstanceCount, static_cast<unsigned int>(_buffers.instanceCount));
    {
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 &&
                         _pageTableBufferAddr != 0 && u64 &&
                         _uGatherInstancesRef >= 0 && _uGatherPageTableRef >= 0;
        if (_uGatherUseBindless >= 0) g->glUniform1ui(_uGatherUseBindless, use ? 1u : 0u);
        if (use)
        {
            u64(_uGatherInstancesRef, static_cast<GLuint64>(_instanceBufferAddr));
            u64(_uGatherPageTableRef, static_cast<GLuint64>(_pageTableBufferAddr));
        }
    }
    const uint32_t groups =
        (static_cast<uint32_t>(_buffers.instanceCount) + 63u) / 64u;
    if (groups > 0)
    {
        g->glDispatchCompute(groups, 1, 1);
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | 0x20u /*VERTEX_ATTRIB_ARRAY*/);
    }
}

void Pipeline::render(osg::GLExtensions* g, const float viewProj[16],
                      const float frustum[24], const float cameraPos[3],
                      const std::vector<uint8_t>& tileActivation,
                      int width, int height,
                      const PbrStyle& pbr)
{
    if (!_initialized) return;
    if (!_geomResidency.resident) {
        if (_geomBudgetEvicted) { /* budget-driven eviction: avoid thrash */ return; }
        if (!ensureGeometryResident(g)) return;
    }
    if (_offscreenTargets)
        ensureRenderTargets(g, width, height);
    // Virtualized instance residency: ensure active-tile chunks are resident (LRU reload).
    if (_instSrc && _instResidency.chunkCount > 0) {
        ++_instResidency.tick;
        _instResidency.loadsThisFrame = 0;
        _texScanItems = 0;
        if (_tileSrc && _tileSrcCount > 0) {
            std::vector<uint32_t> activeTiles;
            activeTiles.reserve(tileActivation.size());
            for (size_t t = 0; t < tileActivation.size() && t < _tileSrcCount; ++t)
                if (tileActivation[t]) activeTiles.push_back((uint32_t)t);
            // Priority: the scheduler's screen priority when provided (it
            // already encodes frustum visibility and projected area), then
            // visible(active+HiZ visible), then nearer distance.
            {
                FVM_SCOPED_TIMER("inst_sort");
                static const bool legacyInstSort =
                    std::getenv("FVM_LEGACY_INST_SORT") != nullptr;
                if (legacyInstSort)
                {
                    std::sort(activeTiles.begin(), activeTiles.end(), [&](uint32_t a, uint32_t b){
                        if (_tileLoadPriority.size() >= _tileSrcCount) {
                            const float pa = _tileLoadPriority[a], pb = _tileLoadPriority[b];
                            if (pa != pb) return pa > pb;
                        }
                        auto visible = [&](uint32_t t)->int {
                            if (_lastTileVisibleMask.size() == _tileSrcCount) return _lastTileVisibleMask[t] ? 0 : 1;
                            return 1;
                        };
                        auto d2 = [&](uint32_t t){
                            const auto& tr = _tileSrc[t];
                            const float cx=(tr.minAabb[0]+tr.maxAabb[0])*0.5f, cy=(tr.minAabb[1]+tr.maxAabb[1])*0.5f, cz=(tr.minAabb[2]+tr.maxAabb[2])*0.5f;
                            const float dx=cx-cameraPos[0], dy=cy-cameraPos[1], dz=cz-cameraPos[2];
                            return dx*dx+dy*dy+dz*dz;
                        };
                        const int va=visible(a), vb=visible(b);
                        if (va != vb) return va < vb;
                        return d2(a) < d2(b);
                    });
                }
                else
                {
                    // Precompute the keys once: the comparator then compares
                    // plain fields instead of recomputing distance/visibility
                    // on every one of the O(T log T) comparisons.
                    struct TileKey { float prio; int32_t visible; float d2; uint32_t tile; };
                    std::vector<TileKey> keys(activeTiles.size());
                    const bool hasPrio = _tileLoadPriority.size() >= _tileSrcCount;
                    const bool hasMask = _lastTileVisibleMask.size() == _tileSrcCount;
                    for (size_t i = 0; i < activeTiles.size(); ++i)
                    {
                        const uint32_t t = activeTiles[i];
                        const auto& tr = _tileSrc[t];
                        const float cx=(tr.minAabb[0]+tr.maxAabb[0])*0.5f, cy=(tr.minAabb[1]+tr.maxAabb[1])*0.5f, cz=(tr.minAabb[2]+tr.maxAabb[2])*0.5f;
                        const float dx=cx-cameraPos[0], dy=cy-cameraPos[1], dz=cz-cameraPos[2];
                        keys[i] = TileKey{ hasPrio ? _tileLoadPriority[t] : 0.0f,
                                           hasMask ? (_lastTileVisibleMask[t] ? 0 : 1) : 1,
                                           dx*dx+dy*dy+dz*dz, t };
                    }
                    std::sort(keys.begin(), keys.end(), [](const TileKey& a, const TileKey& b){
                        if (a.prio != b.prio) return a.prio > b.prio;
                        if (a.visible != b.visible) return a.visible < b.visible;
                        if (a.d2 != b.d2) return a.d2 < b.d2;
                        return a.tile < b.tile;
                    });
                    for (size_t i = 0; i < keys.size(); ++i) activeTiles[i] = keys[i].tile;
                }
            }
            // Texture LRU follows tile priority: touch the texture entries of
            // active tiles from the LEAST to the MOST important, so the view's
            // textures end up most recently used. Bounded scan keeps it cheap.
            bool anyTexturePool = false;
            for (const auto& pool : _buffers.texturePools)
                anyTexturePool = anyTexturePool || pool.array != 0;
            if (anyTexturePool && _buffers.textureCount > 1 &&
                _model.materialCount() > 0 && _model.materialData() && _model.textureData())
            {
                // Precompute tile -> unique texture entries once (same idea as
                // _tileChunks): the per-frame touch pass no longer scans
                // instances.
                if (_tileTextures.size() != _tileSrcCount)
                {
                    _tileTextures.assign(_tileSrcCount, {});
                    for (size_t t = 0; t < _tileSrcCount; ++t)
                    {
                        std::vector<uint32_t>& list = _tileTextures[t];
                        const auto& tr = _tileSrc[t];
                        for (uint32_t i = 0; i < tr.instanceCount; ++i)
                        {
                            const uint32_t gid = _instSrc[tr.instanceOffset + i].geometryId;
                            if (gid >= _buffers.geometryCount) continue;
                            const uint32_t mid = _model.geometry(gid).materialId;
                            if (mid == 0 || mid >= _model.materialCount()) continue;
                            const uint32_t tid = _model.materialData()[mid].textureId;
                            if (tid == 0 || tid >= _buffers.textureCount) continue;
                            list.push_back(tid);
                        }
                        std::sort(list.begin(), list.end());
                        list.erase(std::unique(list.begin(), list.end()), list.end());
                    }
                }
                for (size_t k = activeTiles.size(); k-- > 0;)
                {
                    for (uint32_t tid : _tileTextures[activeTiles[k]])
                    {
                        ++_texScanItems;
                        const uint32_t poolIdx =
                            UploadedBuffers::texturePoolForFormat(_model.textureData()[tid].format);
                        auto& pool = _buffers.texturePools[poolIdx];
                        if (tid < pool.lastUse.size())
                            pool.lastUse[tid] = ++_buffers.textureTick;
                    }
                }
            }
            for (uint32_t t : activeTiles)
                ensureInstanceChunksResident(g, _tileSrc[t].instanceOffset, _tileSrc[t].instanceOffset + _tileSrc[t].instanceCount);
        } else if (_instSrcCount > 0) {
            ensureInstanceChunksResident(g, 0, _instSrcCount);
        }
    }

    // Geometry slab residency (flagged): load needed chunks, LRU-evict to slot cap.
    if (_geomResidency.chunked) {
        ensureGeometryForActive(g, tileActivation);
    }

    // Texture pool residency: keep the entries referenced by materials
    // resident, evicting LRU layers when the pool is capped by the budget.
    ensureTexturesResident(g);

    const int slot = _ringSlot;
    _lastCameraPos[0] = cameraPos[0];
    _lastCameraPos[1] = cameraPos[1];
    _lastCameraPos[2] = cameraPos[2];

    // On-demand GPU buffer residency (tile instance/color ranges + geometry LRU).
    // The chunked instance pool uploads chunks itself and the geometry upload is
    // eager, so the legacy per-tile range upload is redundant once chunks exist;
    // running it on the 1M scene only adds stalls.
    if (_instResidency.chunkCount == 0)
        ensureResidency(g, tileActivation);
    const auto t0 = std::chrono::high_resolution_clock::now();
    // Time the whole cull region on the GPU: the CPU submit cost below is
    // microseconds, the dispatch execution is what actually costs frame time.
    if (_timerActive)
    {
        _cullQueryConsumed[_timerSlot] = false; // slot reused after kTimerSlots frames
        g->glBeginQuery(GL_TIME_ELAPSED, _timerQuery[_timerSlot]);
    }
    resetSlot(g, _buffers.countSsbo[slot], _buffers.commandSsbo[slot]);
    const auto t1 = std::chrono::high_resolution_clock::now();
    cull(g, viewProj, frustum, tileActivation,
         _buffers.countSsbo[slot], _buffers.commandSsbo[slot], /*allowProxy=*/true);
    // Task 3: second-pass retest for Hi-Z-rejected tiles (default off).
    _lastHizRetestCount = 0;
    // The rejected-tile list also feeds the two-pass rescue below. Guards
    // recomputed here (the phase-1 locals live inside cull()): the pyramid
    // must match this viewpoint (hizUsableNow) and phase 1 must actually
    // have produced tileVisible this frame (phase1Ran). Without them the
    // whole-scene-visible shortcut leaves tileVisible all-zero, the build
    // lists every active tile, and the retest cull appends duplicates past
    // the compact-list capacity (counts double, slots overflow).
    const float hizEyeDx = cameraPos[0] - _hizBuildEye[0];
    const float hizEyeDy = cameraPos[1] - _hizBuildEye[1];
    const float hizEyeDz = cameraPos[2] - _hizBuildEye[2];
    const bool hizUsableNow = _hizEnabled && _hizReady && _buffers.tileCount > 0 &&
        _hizBuildEyeValid &&
        (hizEyeDx * hizEyeDx + hizEyeDy * hizEyeDy + hizEyeDz * hizEyeDz) <= 1e-8f;
    const bool sceneAllVisible = !_frustumCulling ||
        (_sceneBoxValid && boxInFrustum(frustum, _sceneMin, _sceneMax));
    const bool phase1Ran = _buffers.tileCount > 0 && (hizUsableNow || !sceneAllVisible);
    if ((_hizRetest || _hizRescue) && _hizEnabled && _hizReady && hizUsableNow && phase1Ran && _buffers.tileCount > 0 && _buffers.tileVisibleSsbo != 0) {
        // GPU-native compact list build (no CPU readback of tileVisible mask).
        if (_hizRetestBuildProgram == 0) {
            std::string src, err2;
            if (loadFile(resolveShaderPath("hiz_retest_build.comp.glsl"), &src)) {
                unsigned int s = 0;
                if (compileShader(g, GL_COMPUTE_SHADER, src.c_str(), &s, &err2) && linkComputeProgram(g, s, &_hizRetestBuildProgram, &err2)) {
                    _uRetestBuildTileCount = g->glGetUniformLocation(_hizRetestBuildProgram, "uTileCount");
                    _uRetestBuildMax = g->glGetUniformLocation(_hizRetestBuildProgram, "uRetestMax");
                } else {
                    std::fprintf(stderr, "[hiz-retest] build shader failed: %s\n", err2.c_str());
                    _hizRetestBuildProgram = 0;
                }
            }
        }
        const uint32_t cap = (_hizRetestMax > 0) ? std::min<uint32_t>(_hizRetestMax, _buffers.tileCount) : _buffers.tileCount;
        if (_hizRetestBuildProgram != 0 && cap > 0) {
            const size_t bytes = (1 + (size_t)cap) * sizeof(uint32_t);
            if (_retestListSsbo == 0) g->glGenBuffers(1, &_retestListSsbo);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _retestListSsbo);
            if (bytes > _retestListCapacity) {
                g->glBufferData(GL_SHADER_STORAGE_BUFFER, (GLsizeiptr)bytes, nullptr, GL_DYNAMIC_DRAW);
                _retestListCapacity = bytes;
            }
            const uint32_t zero = 0;
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, sizeof(uint32_t), &zero); // reset GPU count
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

            g->glUseProgram(_hizRetestBuildProgram);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, _retestListSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.tileVisibleSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.tileActivationSsbo);
            if (_uRetestBuildTileCount >= 0) g->glUniform1ui(_uRetestBuildTileCount, _buffers.tileCount);
            if (_uRetestBuildMax >= 0) g->glUniform1ui(_uRetestBuildMax, cap);
            g->glDispatchCompute((_buffers.tileCount + 255u) / 256u, 1, 1);
            g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            // Dispatch retest over cap; cull shader reads GPU-written retestCount and early-outs.
            _lastHizRetestCount = cap; // dispatch cap (GPU count is authoritative in SSBO)
            _cullRetestPass = true;
            g->glUseProgram(_cullProgram);
            cull(g, viewProj, frustum, tileActivation,
                 _buffers.countSsbo[slot], _buffers.commandSsbo[slot], /*allowProxy=*/true);
            _cullRetestPass = false;
        }
    }
    // Gather the final compact list into the per-instance attribute buffer
    // AFTER the optional retest pass, so instances the retest appended are
    // included (gathering before it left them with stale/previous-frame
    // gather records while their counts and commands had already grown).
    gatherVisible(g, _buffers.countSsbo[slot]);
    const auto t2 = std::chrono::high_resolution_clock::now();
    if (_timerActive)
    {
        g->glEndQuery(GL_TIME_ELAPSED);
        _timerSlot = (_timerSlot + 1) % kTimerSlots;
    }

    // The fence covers the cull dispatch only. Once it has signalled, the
    // counts of this slot are final and can be read back without stalling.
    if (g->glFenceSync && g->glClientWaitSync && g->glDeleteSync)
    {
        osg::GLsync fence = g->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        if (fence)
        {
            if (_ringFence[slot]) g->glDeleteSync(_ringFence[slot]);
            _ringFence[slot] = fence;
            _ringFilled = std::min(_ringFilled + 1, UploadedBuffers::kFrameRingSlots);
        }
    }

    // Snapshot tileVisible into the staging ring for the scheduler's
    // ordering hint (PARITY_ROADMAP 8.2 P0). Copied every frame: phase 1
    // may have been skipped through the all-visible shortcut, in which case
    // the snapshot reads back as all-zero - that merely drops the ordering
    // benefit for one poll, it never gates activation. The fence below
    // covers the cull writes AND the copy, so a signalled slot is final.
    if (_tileMaskValid && g->glFenceSync && g->glClientWaitSync && g->glDeleteSync)
    {
        const PFNGLCOPYBUFFERSUBDATAPROC copyFn = copyBufferSubData();
        if (copyFn)
        {
            const int maskSlot = _tileMaskSlot;
            if (_tileMaskFence[maskSlot]) g->glDeleteSync(_tileMaskFence[maskSlot]);
            g->glBindBuffer(GL_COPY_READ_BUFFER, _buffers.tileVisibleSsbo);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, _tileMaskReadSsbo[maskSlot]);
            copyFn(GL_COPY_READ_BUFFER, 0, GL_COPY_WRITE_BUFFER, 0,
                   static_cast<GLsizeiptr>(_buffers.tileCount * sizeof(uint32_t)));
            g->glBindBuffer(GL_COPY_READ_BUFFER, 0);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);
            osg::GLsync fence = g->glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if (fence)
            {
                _tileMaskFence[maskSlot] = fence;
                _tileMaskConsumed[maskSlot] = false;
            }
            _tileMaskSlot = (maskSlot + 1) % UploadedBuffers::kFrameRingSlots;
        }
    }

    // --- Draw pass -------------------------------------------------------
    const bool useOffscreen = _offscreenTargets && _rt.valid();
    if (useOffscreen)
    {
        g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.sceneFbo);
        if (_mrtEnabled) {
            const GLenum bufs[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
            g->glDrawBuffers(3, bufs);
        } else {
            const GLenum bufs[] = {GL_COLOR_ATTACHMENT0};
            g->glDrawBuffers(1, bufs);
        }
        ::glViewport(0, 0, width, height);
        ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    }
    g->glUseProgram(_drawProgram);
    if (_uViewProjDraw >= 0) g->glUniformMatrix4fv(_uViewProjDraw, 1, GL_FALSE, viewProj);
    if (_uPrevViewProj >= 0) g->glUniformMatrix4fv(_uPrevViewProj, 1, GL_FALSE, _hasPrevViewProj ? _prevViewProj : viewProj);
    if (_uChunkSizeDraw >= 0) g->glUniform1ui(_uChunkSizeDraw, _buffers.chunkSize);
    if (_uChunkCountDraw >= 0) g->glUniform1ui(_uChunkCountDraw, _buffers.chunkCount);
    {
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 && _pageTableBufferAddr != 0 && u64
            && _uInstancesRefDraw >= 0 && _uPageTableRefDraw >= 0;
        if (_uUseBindlessDraw >= 0) g->glUniform1ui(_uUseBindlessDraw, use ? 1u : 0u);
        if (use) {
            u64(_uInstancesRefDraw, (GLuint64)_instanceBufferAddr);
            u64(_uPageTableRefDraw, (GLuint64)_pageTableBufferAddr);
        }
    }
    if (_uCameraPos >= 0) g->glUniform3fv(_uCameraPos, 1, cameraPos);
    if (_uHasColors >= 0) g->glUniform1i(_uHasColors, _buffers.hasColors ? 1 : 0);
    // Material table: only when the file really carries entries (id 0 is the
    // default, so an empty table must not override instance colors).
    if (_uHasMaterials >= 0) g->glUniform1i(_uHasMaterials, _buffers.materialCount > 0 ? 1 : 0);
    if (_uHasTriColors >= 0) g->glUniform1i(_uHasTriColors, _buffers.hasTriColors ? 1 : 0);
    // Texture sampling needs the UV attribute; the geometry slab now manages
    // the UV buffer too, so chunked residency no longer disables it.
    bool anyTexturePool = false;
    for (const auto& pool : _buffers.texturePools)
        anyTexturePool = anyTexturePool || pool.array != 0;
    const bool texturesUsable = anyTexturePool && _buffers.uvVbo != 0;
    _texturesActive = texturesUsable;
    if (_uHasTextures >= 0) g->glUniform1i(_uHasTextures, texturesUsable ? 1 : 0);
    if (_uTextures >= 0) g->glUniform1i(_uTextures, 4);
    if (_uTextures1 >= 0) g->glUniform1i(_uTextures1, 5);
    if (_uRoughness >= 0) g->glUniform1f(_uRoughness, pbr.roughness);
    if (_uMetalness >= 0) g->glUniform1f(_uMetalness, pbr.metalness);
    // Monochrome review mode (roadmap P1): flat neutral albedo, lighting
    // kept, so shape reads without per-instance colors.
    if (_uMono >= 0) g->glUniform1i(_uMono, _displayMode == DisplayMode::Mono ? 1 : 0);
    // uMonoAlbedo was declared in the fragment shader but never resolved or
    // set, so mono mode shaded with a black albedo (specular/rim only).
    if (_uMonoAlbedo >= 0)
    {
        const float monoAlbedo[3] = {0.5f, 0.5f, 0.5f};
        g->glUniform3fv(_uMonoAlbedo, 1, monoAlbedo);
    }
    if (_uLightDir >= 0) g->glUniform3fv(_uLightDir, 1, _lightDir);
    if (_uLightIntensity >= 0) g->glUniform1f(_uLightIntensity, _lightIntensity);

    // All draw-state SSBO/texture bindings in one place. The rescue cull,
    // gather compute and Hi-Z passes between the main draw and the rescue /
    // transparent draws rebind several of these units (5, 7, texture units
    // 4/5...), so those later draws must re-run this instead of trusting the
    // main draw's bindings - previously they read gather/geometry buffers in
    // place of the records/colors they expected.
    // Bindless buffer (NV_shader_buffer_load): buffers resident + GPU addresses acquired (enabled/checked).
    // SSBO binding stays name-based for correctness (address-range/pointer paths not viable on this stack).
    const auto bindDrawState = [&]() {
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);
        // Per-face colors (bindings 8/9), read by vertex/fragment under
        // uHasTriColors.
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.triColorRangeSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.triColorSsbo);
        // Material table (binding 14), read by the vertex stage under uHasMaterials.
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 14, _buffers.materialSsbo);
        // Proxy instance list (binding 10), read by the proxy vertex path only.
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
        // Selection mask (binding 11), read by the fragment stage for the
        // multi-select highlight tint.
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, _buffers.selectionSsbo);
        for (uint32_t p = 0; p < 2; ++p)
        {
            const auto& pool = _buffers.texturePools[p];
            if (pool.pageSsbo)
                g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 15 + p, pool.pageSsbo);
            if (pool.array == 0) continue;
            g->glActiveTexture(GL_TEXTURE4 + p);
            ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
            g->glActiveTexture(GL_TEXTURE0);
        }
    };
    bindDrawState();

    // Interaction LOD proxy (PARITY_ROADMAP 8.2 P0): same decision the cull
    // pass used, so the routing and the draw can never disagree.
    const bool proxyDrawn = lodProxyActive();

    // Main triangle/edge passes use the gathered per-instance attributes
    // (one fetch per instance). The proxy and pick passes keep the old
    // compact-list path, so the flag is toggled around those draws.
    const bool gatherDraw = _buffers.gatherVao != 0 && _buffers.gatherSsbo != 0;
    g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
    if (_uUseInstanceAttributesDraw >= 0)
        g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
    // Critical: indirect commands come from GL_DRAW_INDIRECT_BUFFER, not SSBO.
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
    // Two-pass transparency: when the model classifies any geometry as
    // transparent and blending is enabled, opaque geometries draw first
    // (depth writes on, no blend), then transparent geometries far-to-near
    // with blending and depth writes off. Models without transparency keep
    // the legacy single-draw path byte-identical (frame hashes included);
    // --no-alpha-blend forces that path too (glass renders opaque).
    const bool twoPassTransparent = _alphaBlend && _buffers.hasTransparency();
    // MRT (TAA/normal) renders three color attachments: color, normal,
    // velocity. A global glBlendFunc would alpha-blend the normal and velocity
    // buffers too, corrupting TAA motion vectors for transparent surfaces.
    // With indexed blending (GL 4.0+) blend only attachment 0 and leave 1/2
    // unblended. Non-MRT keeps the original global blend byte-for-byte.
    using BlendFunciProc = void (APIENTRY *)(GLuint, GLenum, GLenum);
    static auto blendFunci = reinterpret_cast<BlendFunciProc>(
        wglGetProcAddress("glBlendFunci"));
    const bool mrtIndexedBlend = useOffscreen && _mrtEnabled && blendFunci != nullptr;
    const auto sceneBlendFunc = [&](GLenum src, GLenum dst) {
        if (mrtIndexedBlend)
        {
            blendFunci(0, src, dst);
            blendFunci(1, GL_ONE, GL_ZERO);
            blendFunci(2, GL_ONE, GL_ZERO);
        }
        else
            ::glBlendFunc(src, dst);
    };
    const uint32_t geomTotal = static_cast<uint32_t>(_buffers.geometryCount);
    bool rescueDrawn = false;
    const auto drawTriangleRuns = [&](uint32_t segmentBase) {
        if (!twoPassTransparent)
        {
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    static_cast<size_t>(segmentBase) * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(geomTotal),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            return;
        }
        for (const auto& run : _buffers.opaqueRuns)
        {
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    static_cast<size_t>(segmentBase + run.first) * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(run.second - run.first),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        }
    };
    // Approximate per-instance transparency (legacy single-pass path): alpha
    // blending with depth writes kept on. Fully opaque scenes are unaffected
    // (alpha = 1 makes the blend an identity), transparent-on-top still
    // blends, but a transparent surface drawn BEFORE something behind it
    // hides that geometry - no sort, documented v1 limitation (roadmap
    // 3.2a). The proxy MDI below shares the same blend state.
    if (_buffers.hasColors && _alphaBlend && !twoPassTransparent)
    {
        ::glEnable(GL_BLEND);
        sceneBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }
    if (_timerActive)
    {
        _drawQueryConsumed[_drawSlot] = false; // slot reused after kTimerSlots frames
        g->glBeginQuery(GL_TIME_ELAPSED, _drawQuery[_drawSlot]);
    }
    // Display mode (roadmap P1): wireframe rasterizes the triangle pass as
    // lines. Depth handling is unchanged, so picking, culling and the proxy
    // path keep working; only the rasterization of the main pass changes.
    const bool wireframe = _displayMode == DisplayMode::Wireframe;
    // Optional depth prepass (same MDI/cull result): fill depth first, then
    // shade with LEQUAL to cut overdraw. Reuses Hi-Z/SSAO depth produced later.
    if (_depthPrepass)
    {
        ::glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        // Two-pass mode: the prepass fills depth from opaque geometries only,
        // so transparent surfaces never occlude what is behind them.
        drawTriangleRuns(0);
        ::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        ::glDepthFunc(GL_LEQUAL);
    }
    if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    drawTriangleRuns(0);
    if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    if (_depthPrepass) ::glDepthFunc(GL_LESS);
    // Feature edges (roadmap P0): crease/boundary lines over the SAME compact
    // instances. Depth writes are disabled and polygon-offset-line pulls the
    // lines toward the viewer, so the edge pass never changes the depth
    // buffer - occlusion, Hi-Z and every baseline frame hash stay valid.
    // Wireframe already draws every triangle edge, so the overlay is skipped.
    const bool edgesDrawn = _edgesEnabled && !wireframe && _buffers.hasEdges &&
                            _buffers.edgeVao != 0;
    if (edgesDrawn)
    {
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 1);
        ::glEnable(GL_POLYGON_OFFSET_LINE);
        ::glPolygonOffset(-1.0f, -1.0f);
        ::glDepthMask(GL_FALSE);
        g->glBindVertexArray(_buffers.gatherEdgeVao ? _buffers.gatherEdgeVao
                                                    : _buffers.edgeVao);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw,
                           _buffers.gatherEdgeVao ? 1 : 0);
        if (!twoPassTransparent)
        {
            g->glMultiDrawElementsIndirect(
                GL_LINES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    _buffers.geometryCount * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(_buffers.geometryCount),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        }
        else
        {
            // Two-pass mode: feature edges only for opaque geometries - ink
            // lines on glass would read as solid cracks floating in space.
            for (const auto& run : _buffers.opaqueRuns)
            {
                g->glMultiDrawElementsIndirect(
                    GL_LINES, GL_UNSIGNED_INT,
                    reinterpret_cast<const void*>(
                        static_cast<size_t>(geomTotal + run.first) * sizeof(DrawElementsIndirectCommand)),
                    static_cast<GLsizei>(run.second - run.first),
                    static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            }
        }
        ::glDepthMask(GL_TRUE);
        ::glDisable(GL_POLYGON_OFFSET_LINE);
        g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 0);
    }
    if (proxyDrawn)
    {
        // Second MDI: one command at index geometryCount, selected via the
        // byte offset. The cube VAO owns its index buffer; the indirect
        // binding still points at this slot's command buffer. Proxy boxes
        // keep per-instance color and pick-id semantics (identical vertex
        // shader), so the visual language of the scene is preserved.
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, 0);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, 0);
        g->glBindVertexArray(_buffers.cubeVao);
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        g->glMultiDrawElementsIndirect(
            GL_TRIANGLES, GL_UNSIGNED_INT,
            reinterpret_cast<const void*>(
                _buffers.proxyCommandIndex() * sizeof(DrawElementsIndirectCommand)),
            1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
        // VAO 0 (unbind) happens in the shared tail below.
    }
    // --- GPU two-pass occlusion rescue (opt-in) ---------------------------
    // Second pass inside the same frame: rebuild the pyramid from the depth
    // pass 1 just wrote, re-test the tiles Hi-Z rejected, and draw only the
    // rescued instances through the rescue command segment.
    if (_hizRescue && _hizEnabled && _retestListSsbo != 0 && _lastHizRetestCount > 0)
    {
        updateHiZ(g, width, height, cameraPos);
        _hizFreshForFrame = true;
        // Seed the rescue counts with the pass-1 counts: rescue slots then
        // continue after the pass-1 entries instead of overwriting them.
        const PFNGLCOPYBUFFERSUBDATAPROC copyFn = copyBufferSubData();
        if (copyFn)
        {
            g->glBindBuffer(GL_COPY_READ_BUFFER, _buffers.countSsbo[slot]);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, _buffers.countSsbo[slot]);
            copyFn(GL_COPY_READ_BUFFER, 0, GL_COPY_WRITE_BUFFER,
                   static_cast<GLintptr>(_buffers.rescueCountIndex() * sizeof(uint32_t)),
                   static_cast<GLsizeiptr>(_buffers.geometryCount * sizeof(uint32_t)));
            g->glBindBuffer(GL_COPY_READ_BUFFER, 0);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);

            _cullRetestPass = true;
            cull(g, viewProj, frustum, tileActivation,
                 _buffers.countSsbo[slot], _buffers.commandSsbo[slot],
                 /*allowProxy=*/false, /*rescue=*/true);
            _cullRetestPass = false;
            // Re-gather: the rescue appended compact-list slots after pass 1.
            gatherVisible(g, _buffers.countSsbo[slot],
                          static_cast<uint32_t>(_buffers.rescueCountIndex()));
            // Second MDI over the rescue triangle segment. The command's
            // baseInstance points at the appended range, so pass-1 instances
            // are never redrawn.
            if (_buffers.gatherVao != 0)
            {
                g->glUseProgram(_drawProgram);
                g->glBindVertexArray(_buffers.gatherVao);
                if (_uUseInstanceAttributesDraw >= 0)
                    g->glUniform1i(_uUseInstanceAttributesDraw, 1);
                if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
                g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
                // The rescue cull/gather compute above rebound SSBO units
                // 5/7 (and Hi-Z may have clobbered texture units 4/5):
                // restore the draw bindings before issuing the MDI.
                bindDrawState();
                if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
                drawTriangleRuns(static_cast<uint32_t>(_buffers.rescueTriangleCommandIndex()));
                if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
                rescueDrawn = true;
            }
        }
    }
    // --- Transparent pass (two-pass mode) ----------------------------------
    // Runs after every opaque draw above (main, edges, proxy, rescue), so
    // the depth buffer already holds opaque depth only - transparent
    // surfaces test against it but never write it, and the Hi-Z pyramid the
    // rescue pass built from that depth stays valid. Geometries are drawn
    // far-to-near by their upload-time center distance to the camera; the
    // sort is skipped for very large transparent sets (index order kept).
    // Instances sharing one geometry keep compact-list order - per-instance
    // sorting inside a geometry is the remaining limitation (roadmap 3.2a).
    if (twoPassTransparent)
    {
        // Cached far-to-near order: resort only when the camera moved by
        // more than 5% of the transparent set's spread since the last sort
        // (per-frame copy+sort was pure overhead for a static camera, and
        // rebuilding the vector allocated every frame).
        const float eyeDx = cameraPos[0] - _transparentSortEye[0];
        const float eyeDy = cameraPos[1] - _transparentSortEye[1];
        const float eyeDz = cameraPos[2] - _transparentSortEye[2];
        const float resortThresh = std::max(_transparentSortRadius * 0.05f, 1e-3f);
        const bool resort = !_transparentSortValid ||
            _transparentOrder.size() != _buffers.transparentGeometries.size() ||
            eyeDx * eyeDx + eyeDy * eyeDy + eyeDz * eyeDz > resortThresh * resortThresh;
        if (resort)
        {
            _transparentOrder = _buffers.transparentGeometries;
            _transparentSortRadius = 0.0f;
            if (_transparentOrder.size() <= 2048 &&
                _buffers.geometryCenters.size() == _buffers.geometryCount &&
                _transparentOrder.size() > 1)
            {
                double cx = 0.0, cy = 0.0, cz = 0.0;
                for (const uint32_t geom : _transparentOrder)
                {
                    cx += _buffers.geometryCenters[geom][0];
                    cy += _buffers.geometryCenters[geom][1];
                    cz += _buffers.geometryCenters[geom][2];
                }
                const double inv = 1.0 / static_cast<double>(_transparentOrder.size());
                cx *= inv; cy *= inv; cz *= inv;
                float radius = 0.0f;
                for (const uint32_t geom : _transparentOrder)
                {
                    const auto& c = _buffers.geometryCenters[geom];
                    const float dx = c[0] - static_cast<float>(cx);
                    const float dy = c[1] - static_cast<float>(cy);
                    const float dz = c[2] - static_cast<float>(cz);
                    radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz));
                }
                _transparentSortRadius = radius;
                const float ex = cameraPos[0], ey = cameraPos[1], ez = cameraPos[2];
                std::sort(_transparentOrder.begin(), _transparentOrder.end(),
                          [&](uint32_t a, uint32_t b) {
                    const auto& ca = _buffers.geometryCenters[a];
                    const auto& cb = _buffers.geometryCenters[b];
                    const float da = (ca[0] - ex) * (ca[0] - ex) +
                                     (ca[1] - ey) * (ca[1] - ey) +
                                     (ca[2] - ez) * (ca[2] - ez);
                    const float db = (cb[0] - ex) * (cb[0] - ex) +
                                     (cb[1] - ey) * (cb[1] - ey) +
                                     (cb[2] - ez) * (cb[2] - ez);
                    return da > db; // far first
                });
            }
            _transparentSortEye[0] = cameraPos[0];
            _transparentSortEye[1] = cameraPos[1];
            _transparentSortEye[2] = cameraPos[2];
            _transparentSortValid = true;
        }
        g->glUseProgram(_drawProgram);
        g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 0);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
        // Compute passes above (rescue cull/gather, Hi-Z) rebound SSBO and
        // texture units; restore the draw bindings before blending.
        bindDrawState();
        ::glEnable(GL_BLEND);
        sceneBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        ::glDepthMask(GL_FALSE);
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        const size_t rescueBase = _buffers.rescueTriangleCommandIndex();
        for (const uint32_t geom : _transparentOrder)
        {
            // Geometries with no instances would issue an empty MDI; skip.
            if (geom < _buffers.geometryCapacity.size() &&
                _buffers.geometryCapacity[geom] == 0)
                continue;
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    static_cast<size_t>(geom) * sizeof(DrawElementsIndirectCommand)),
                1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            if (rescueDrawn)
            {
                g->glMultiDrawElementsIndirect(
                    GL_TRIANGLES, GL_UNSIGNED_INT,
                    reinterpret_cast<const void*>(
                        (rescueBase + geom) * sizeof(DrawElementsIndirectCommand)),
                    1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            }
        }
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        ::glDepthMask(GL_TRUE);
        ::glDisable(GL_BLEND);
    }
    if (_timerActive)
    {
        // The query covers BOTH indirect draws: the proxy pass is part of
        // the draw cost the budget controller targets.
        g->glEndQuery(GL_TIME_ELAPSED);
        _drawSlot = (_drawSlot + 1) % kTimerSlots;
    }
    if (_buffers.hasColors && _alphaBlend && !twoPassTransparent) ::glDisable(GL_BLEND);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    // SSAO after the scene: multiplies the finished frame by the AO factor
    // (depth-only, no scene color target). Included in the draw timing below
    // because it is part of the frame's rendering cost. Wireframe lines are
    // not shaded surfaces, so the effect is skipped there.
    if (_ssaoEnabled && !wireframe && width > 0 && height > 0)
        renderSsao(g, width, height, viewProj, cameraPos);

    if (useOffscreen)
    {
        const bool useTaa = _taaEnabled && _mrtEnabled && _rt.historyFbo[0] && _rt.velocityTex;
        if (useTaa) {
            resolveTaa(g, width, height);
            g->glBindFramebuffer(GL_READ_FRAMEBUFFER, _rt.historyFbo[_rt.historyIndex]);
            g->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                 GL_COLOR_BUFFER_BIT, GL_LINEAR);
            g->glBindFramebuffer(GL_READ_FRAMEBUFFER, _rt.sceneFbo);
            g->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                 GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        } else {
            // Composite: blit scene (ColorHDR+Depth) to default framebuffer so
            // presentation/frame-hash/picking readback see the same result.
            g->glBindFramebuffer(GL_READ_FRAMEBUFFER, _rt.sceneFbo);
            g->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                 GL_COLOR_BUFFER_BIT, GL_NEAREST);
            g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                                 GL_DEPTH_BUFFER_BIT, GL_NEAREST);
            g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }
    }

    const auto t3 = std::chrono::high_resolution_clock::now();
    _stats.drawCalls = 1 + (edgesDrawn ? 1 : 0) + (proxyDrawn ? 1 : 0) +
        (twoPassTransparent
             ? static_cast<int>(_buffers.transparentGeometries.size()) * (rescueDrawn ? 2 : 1)
             : 0);
    _stats.cullMs = std::chrono::duration<float, std::milli>(t2 - t1).count();
    _stats.drawMs = std::chrono::duration<float, std::milli>(t3 - t2).count();

    std::memcpy(_prevViewProj, viewProj, sizeof(_prevViewProj));
    _hasPrevViewProj = true;
    _ringSlot = (slot + 1) % UploadedBuffers::kFrameRingSlots;
}

void Pipeline::resolveTaa(osg::GLExtensions* g, int width, int height)
{
    const SharedPrograms& s = sharedPrograms();
    if (!_taaEnabled || !s.taa || !_rt.colorTex || !_rt.velocityTex) return;
    if (_rt.historyFbo[0] == 0 || _rt.historyFbo[1] == 0) return;
    const int prev = _rt.historyIndex;
    const int next = 1 - prev;
    g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.historyFbo[next]);
    ::glViewport(0, 0, width, height);
    ::glDisable(GL_DEPTH_TEST);
    ::glDepthMask(GL_FALSE);
    g->glUseProgram(s.taa);

    using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
    using MakeResidentProc = void (APIENTRY *)(GLuint64);
    using UniformHandleProc = void (APIENTRY *)(GLint, GLuint64);
    static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
    static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
    static auto uniformHandle = reinterpret_cast<UniformHandleProc>(wglGetProcAddress("glUniformHandleui64ARB"));
    if (getTexHandle && makeResident && uniformHandle) {
        auto bindH = [&](GLint loc, unsigned int tex){
            if (loc < 0) return; GLuint64 h = getTexHandle(tex); makeResident(h); uniformHandle(loc, h); };
        bindH(s.uTaaCurrent, _rt.colorTex);
        bindH(s.uTaaHistory, _rt.historyTex[_rt.historyValid ? prev : next]);
        bindH(s.uTaaVelocity, _rt.velocityTex);
    } else {
        g->glActiveTexture(GL_TEXTURE0); ::glBindTexture(GL_TEXTURE_2D, _rt.colorTex);
        if (s.uTaaCurrent >= 0) g->glUniform1i(s.uTaaCurrent, 0);
        g->glActiveTexture(GL_TEXTURE1); ::glBindTexture(GL_TEXTURE_2D, _rt.historyTex[_rt.historyValid ? prev : next]);
        if (s.uTaaHistory >= 0) g->glUniform1i(s.uTaaHistory, 1);
        g->glActiveTexture(GL_TEXTURE2); ::glBindTexture(GL_TEXTURE_2D, _rt.velocityTex);
        if (s.uTaaVelocity >= 0) g->glUniform1i(s.uTaaVelocity, 2);
    }
    if (s.uTaaHasHistory >= 0) g->glUniform1i(s.uTaaHasHistory, _rt.historyValid ? 1 : 0);
    if (s.uTaaTexel >= 0) g->glUniform2f(s.uTaaTexel, 1.0f / (float)width, 1.0f / (float)height);
    if (s.uTaaJitterUv >= 0) g->glUniform2f(s.uTaaJitterUv, _taaJitter[0], _taaJitter[1]);
    if (s.uTaaPrevJitterUv >= 0) g->glUniform2f(s.uTaaPrevJitterUv, _taaPrevJitter[0], _taaPrevJitter[1]);

    if (_emptyVao == 0) g->glGenVertexArrays(1, &_emptyVao);
    g->glBindVertexArray(_emptyVao);
    ::glDrawArrays(GL_TRIANGLES, 0, 3);
    g->glBindVertexArray(0);

    // Restore the state this pass borrowed (depth test/mask): the caller
    // continues with the scene draw / present right after resolve, and the
    // old code left depth testing OFF for whatever ran next.
    ::glEnable(GL_DEPTH_TEST);
    ::glDepthMask(GL_TRUE);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    _rt.historyIndex = next;
    _rt.historyValid = true;
}

void Pipeline::renderPick(osg::GLExtensions* g, const float viewProj[16],
                          const float frustum[24], const float cameraPos[3],
                          const std::vector<uint8_t>& tileActivation,
                          PickTarget* target, float ndcX, float ndcY)
{
    (void)cameraPos;
    if (!_initialized || !target) return;
    if (!_geomResidency.resident) {
        if (_geomBudgetEvicted) { /* budget-driven eviction: avoid thrash */ return; }
        if (!ensureGeometryResident(g)) return;
    }

    if (_geomResidency.chunked) {
        ensureGeometryForActive(g, tileActivation);
    }

    // The pick pass uses its own count/command buffers so that a click never
    // disturbs the ring slot that the main draw is about to consume.
    // Ensure GPU data is resident for active tiles (chunked pool owns this).
    if (_instResidency.chunkCount == 0)
        ensureResidency(g, tileActivation);
    // Picking never degrades: full geometry for every visible instance.
    resetSlot(g, _buffers.pickCountSsbo, _buffers.pickCommandSsbo);
    cull(g, viewProj, frustum, tileActivation,
         _buffers.pickCountSsbo, _buffers.pickCommandSsbo, /*allowProxy=*/false);

    float pickViewProj[16];
    makePickViewProj(viewProj, ndcX, ndcY, pickViewProj);

    // Save caller GL state the pick target pass borrows (viewport, clear
    // color, blend). The old code left the 1x1 viewport and pick clear color
    // in place, and never disabled blending for the R32UI target - with
    // blending on, writes to an integer target are undefined.
    GLint savedViewport[4] = {0, 0, 0, 0};
    GLfloat savedClear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ::glGetIntegerv(GL_VIEWPORT, savedViewport);
    ::glGetFloatv(GL_COLOR_CLEAR_VALUE, savedClear);
    const GLboolean savedBlend = ::glIsEnabled(GL_BLEND);
    ::glDisable(GL_BLEND);

    target->bind(g);
    ::glViewport(0, 0, target->fboWidth(), target->fboHeight());
    ::glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    g->glUseProgram(_pickProgram);
    if (_uUseInstanceAttributesPick >= 0)
        g->glUniform1i(_uUseInstanceAttributesPick, 0); // pick uses the compact list
    if (_uViewProjPick >= 0) g->glUniformMatrix4fv(_uViewProjPick, 1, GL_FALSE, pickViewProj);
    {
        GLint cs = g->glGetUniformLocation(_pickProgram, "uChunkSize");
        GLint cc = g->glGetUniformLocation(_pickProgram, "uChunkCount");
        if (cs>=0) g->glUniform1ui(cs,_buffers.chunkSize);
        if (cc>=0) g->glUniform1ui(cc,_buffers.chunkCount);
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        GLint uUse = g->glGetUniformLocation(_pickProgram, "uUseBindlessBuffers");
        GLint ir = g->glGetUniformLocation(_pickProgram, "uInstancePtr");
        GLint pr = g->glGetUniformLocation(_pickProgram, "uPageTablePtr");
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 && _pageTableBufferAddr != 0 && u64 && ir >= 0 && pr >= 0;
        if (uUse>=0) g->glUniform1ui(uUse, use?1u:0u);
        if (use) { u64(ir, (GLuint64)_instanceBufferAddr); u64(pr, (GLuint64)_pageTableBufferAddr); }
    }
    // The pick program shares instance.vert; colors are never read here
    // (pick.frag writes the instance id only, and the R32UI target must
    // never blend). uProxyDraw stays -1 so the proxy path is dead code in
    // this pass even while an interaction frame armed it.
    if (_uHasColorsPick >= 0) g->glUniform1i(_uHasColorsPick, 0);
    if (_uHasMaterialsPick >= 0) g->glUniform1i(_uHasMaterialsPick, 0);
    if (_uHasTriColorsPick >= 0) g->glUniform1i(_uHasTriColorsPick, 0);
    if (_uProxyDrawPick >= 0) g->glUniform1i(_uProxyDrawPick, -1);

    // Bindless buffer (NV_shader_buffer_load): buffers resident + GPU addresses acquired (enabled/checked).
    // SSBO binding stays name-based for correctness (address-range/pointer paths not viable on this stack).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.triColorRangeSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.triColorSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 14, _buffers.materialSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);

    g->glBindVertexArray(_buffers.vao);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.pickCommandSsbo);
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    target->unbind(g);
    // Restore the borrowed state (see save above).
    ::glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
    ::glClearColor(savedClear[0], savedClear[1], savedClear[2], savedClear[3]);
    if (savedBlend) ::glEnable(GL_BLEND);
}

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

void Pipeline::applyVisibleOverrides(osg::GLExtensions* g, uint32_t chunk, int32_t slot)
{
    if (_visibleOverrides.empty() || slot < 0 || _instResidency.chunkSize == 0)
        return;
    const uint32_t cs = _instResidency.chunkSize;
    const uint32_t begin = chunk * cs;
    const uint32_t end = std::min(begin + cs, static_cast<uint32_t>(_buffers.instanceCount));
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
    for (const auto& kv : _visibleOverrides)
    {
        const uint32_t id = kv.first;
        if (id < begin || id >= end) continue;
        const size_t offset = (static_cast<size_t>(slot) * cs + (id - begin)) * sizeof(InstanceRecord)
                            + offsetof(InstanceRecord, visible);
        const uint32_t value = kv.second;
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           static_cast<GLintptr>(offset), sizeof(uint32_t), &value);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void Pipeline::setVisible(uint32_t instanceId, bool visible, osg::GLExtensions* g)
{
    if (instanceId >= _buffers.instanceCount) return;
    // Scene content changed: a static-camera Hi-Z pyramid built from the old
    // depth would be stale. Mark dirty so updateHiZ() rebuilds once; do NOT
    // clear _hizReady, which would change cull()'s use-side path mid-validate.
    _hizDirty = true;
    const uint32_t value = visible ? 1u : 0u;
    // Record first: if the chunk is not resident (or is evicted/reloaded
    // later), the override is re-applied by applyVisibleOverrides after the
    // chunk upload copies pristine data from the mmap source.
    _visibleOverrides[instanceId] = value;
    // instanceSsbo is the resident POOL, not the logical array: translate
    // through the page table exactly like cull/gather do. The old code
    // wrote the logical offset into the pool, corrupting whichever instance
    // happened to live at that pool slot once slots were capped/evicted.
    uint32_t poolIndex = instanceId;
    if (!_instResidency.slotOfChunk.empty() && _instResidency.chunkSize > 0)
    {
        const uint32_t chunk = instanceId / _instResidency.chunkSize;
        if (chunk >= _instResidency.slotOfChunk.size()) return;
        const int32_t slot = _instResidency.slotOfChunk[chunk];
        if (slot < 0) return; // not resident; override applies on upload
        poolIndex = static_cast<uint32_t>(slot) * _instResidency.chunkSize +
                    (instanceId % _instResidency.chunkSize);
    }
    const size_t offset = poolIndex * sizeof(InstanceRecord)
                        + offsetof(InstanceRecord, visible);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       static_cast<GLintptr>(offset), sizeof(uint32_t), &value);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void Pipeline::uploadSelection(osg::GLExtensions* g, const uint32_t* mask, size_t count)
{
    if (!_initialized || !_buffers.selectionSsbo) return;
    const size_t n = std::min(count, _buffers.instanceCount);
    if (n == 0) return;
    // Selection highlight changes rendered content; mark the static pyramid
    // dirty so the build-side gate cannot reuse stale depth.
    _hizDirty = true;
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.selectionSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                       static_cast<GLsizeiptr>(n * sizeof(uint32_t)), mask);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

// ---------------------------------------------------------------------------
// Hi-Z occlusion (PARITY_ROADMAP 4.4)
// ---------------------------------------------------------------------------

void Pipeline::destroyHiZ(osg::GLExtensions* g)
{
    if (_depthFbo && g->glDeleteFramebuffers)
        g->glDeleteFramebuffers(1, &_depthFbo);
    _depthFbo = 0;
    if (_depthTex)
        ::glDeleteTextures(1, &_depthTex);
    _depthTex = 0;
    for (unsigned int& tex : _hizTex)
    {
        if (tex) ::glDeleteTextures(1, &tex);
        tex = 0;
    }
    _hizLevels = 0;
    _hizW = _hizH = 0;
    _depthW = _depthH = 0;
    _hizReady = false;
    _hizBuildEyeValid = false;
    _hizDirty = false;
    // SSAO shares this teardown path: both effects consume the depth copy.
    if (_ssaoTex) ::glDeleteTextures(1, &_ssaoTex);
    _ssaoTex = 0;
    _ssaoW = _ssaoH = 0;
    if (_emptyVao) g->glDeleteVertexArrays(1, &_emptyVao);
    _emptyVao = 0;
}

bool Pipeline::ensureRenderTargets(osg::GLExtensions* g, int width, int height)
{
    if (!g || width <= 0 || height <= 0) return false;
    if (_rt.width == width && _rt.height == height && _rt.sceneFbo && _rt.colorTex && _rt.depthTex) return true;
    destroyRenderTargets(g);
    _rt.width = width; _rt.height = height;

    ::glGenTextures(1, &_rt.colorTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.colorTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    ::glGenTextures(1, &_rt.depthTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.depthTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, width, height, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    ::glGenTextures(1, &_rt.aoTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.aoTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, width, height, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

    // MRT-ready optional buffers (normal/velocity) for future TAA/SSAO.
    ::glGenTextures(1, &_rt.normalTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.normalTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    ::glGenTextures(1, &_rt.velocityTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.velocityTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, width, height, 0, GL_RG, GL_HALF_FLOAT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    g->glGenFramebuffers(1, &_rt.sceneFbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.sceneFbo);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, _rt.colorTex, 0);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, _rt.normalTex, 0);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT2, GL_TEXTURE_2D, _rt.velocityTex, 0);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, _rt.depthTex, 0);
    const GLenum drawBufs[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
    g->glDrawBuffers(3, drawBufs);
    // TAA history ping-pong (color only)
    for (int i = 0; i < 2; ++i) {
        ::glGenTextures(1, &_rt.historyTex[i]);
        ::glBindTexture(GL_TEXTURE_2D, _rt.historyTex[i]);
        ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g->glGenFramebuffers(1, &_rt.historyFbo[i]);
        g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.historyFbo[i]);
        g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, _rt.historyTex[i], 0);
        const GLenum db = GL_COLOR_ATTACHMENT0;
        g->glDrawBuffers(1, &db);
        if (g->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { g->glBindFramebuffer(GL_FRAMEBUFFER,0); destroyRenderTargets(g); return false; }
    }
    _rt.historyIndex = 0; _rt.historyValid = false;

    // Bind the scene FBO before checking it: the loop above left a history
    // FBO bound, so the unbound check validated the wrong target and an
    // incomplete scene FBO passed as "ready".
    g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.sceneFbo);
    const GLenum status = g->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        destroyRenderTargets(g);
        return false;
    }
    return true;
}

void Pipeline::releaseOptionalGpuResources(osg::GLExtensions* g)
{
    // Real reclaim for optional targets (VRAM residency policy).
    destroyHiZ(g);
    destroyRenderTargets(g);
    // The texture array is NOT dropped here: the VRAM budget shrinks its
    // layer pool instead (setTexturePoolSlots), so textures stay available
    // through the page table at a lower residency.
    _hizEnabled = false;
    _ssaoEnabled = false;
}

void Pipeline::destroyRenderTargets(osg::GLExtensions* g)
{
    if (_rt.sceneFbo && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.sceneFbo);
    if (_rt.depthFbo && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.depthFbo);
    for (int i=0;i<2;++i) { if (_rt.historyFbo[i] && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.historyFbo[i]); _rt.historyFbo[i]=0; }
    auto delTex = [&](unsigned int& t){ if (t) { ::glDeleteTextures(1, &t); t = 0; } };
    delTex(_rt.colorTex); delTex(_rt.depthTex); delTex(_rt.normalTex); delTex(_rt.velocityTex);
    delTex(_rt.aoTex); delTex(_rt.aoBlurTex); delTex(_rt.postTex);
    delTex(_rt.historyTex[0]); delTex(_rt.historyTex[1]);
    _rt.sceneFbo = 0; _rt.depthFbo = 0; _rt.width = 0; _rt.height = 0;
    _rt.historyValid = false; _rt.historyIndex = 0;
}

bool Pipeline::captureDepth(osg::GLExtensions* g, int width, int height)
{
    if (!g->glGenFramebuffers || !g->glFramebufferTexture2D || !g->glTexStorage2D ||
        !g->glBlitFramebuffer)
        return false;
    if (_depthTex == 0 || _depthW != width || _depthH != height)
    {
        if (_depthFbo) g->glDeleteFramebuffers(1, &_depthFbo);
        if (_depthTex) ::glDeleteTextures(1, &_depthTex);
        _depthFbo = 0;
        _depthTex = 0;
        // GL_DEPTH_COMPONENT24 matches what the OSG window provides, which
        // keeps the blit format-compatible on all drivers.
        ::glGenTextures(1, &_depthTex);
        ::glBindTexture(GL_TEXTURE_2D, _depthTex);
        g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, width, height);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        g->glGenFramebuffers(1, &_depthFbo);
        g->glBindFramebuffer(GL_FRAMEBUFFER, _depthFbo);
        g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, _depthTex, 0);
        ::glDrawBuffer(GL_NONE);
        ::glReadBuffer(GL_NONE);
        const GLenum status = g->glCheckFramebufferStatus(GL_FRAMEBUFFER);
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            if (_depthFbo) g->glDeleteFramebuffers(1, &_depthFbo);
            if (_depthTex) ::glDeleteTextures(1, &_depthTex);
            _depthFbo = 0;
            _depthTex = 0;
            _depthW = _depthH = 0;
            return false;
        }
        _depthW = width;
        _depthH = height;
    }
    const unsigned int srcFbo = (_offscreenTargets && _rt.sceneFbo) ? _rt.sceneFbo : 0u;
    g->glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFbo);
    // MSAA source: a multisample->single depth blit resolves with an
    // implementation-chosen sample, which is NOT conservative for a max-depth
    // Hi-Z pyramid (holes). The viewer already disables Hi-Z under MSAA;
    // enforce it here too so no caller builds a pyramid from resolved depth.
    GLint srcSamples = 0;
    ::glGetIntegerv(GL_SAMPLES, &srcSamples);
    if (srcSamples > 0)
    {
        g->glBindFramebuffer(GL_FRAMEBUFFER, (_offscreenTargets && _rt.sceneFbo) ? _rt.sceneFbo : 0u);
        ::glBindTexture(GL_TEXTURE_2D, 0);
        return false;
    }
    g->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, _depthFbo);
    g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                         GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    // restore: keep scene FBO bound when offscreen path is active
    g->glBindFramebuffer(GL_FRAMEBUFFER, (_offscreenTargets && _rt.sceneFbo) ? _rt.sceneFbo : 0u);
    ::glBindTexture(GL_TEXTURE_2D, 0);
    return true;
}

bool Pipeline::createHiZ(osg::GLExtensions* g, int width, int height)
{
    destroyHiZ(g);
    if (!g->glGenFramebuffers || !g->glFramebufferTexture2D || !g->glTexStorage2D ||
        !g->glBindImageTexture || !g->glBlitFramebuffer)
        return false;

    // Depth copy target. GL_DEPTH_COMPONENT24 matches what the OSG window
    // provides, which keeps the blit format-compatible on all drivers.
    ::glGenTextures(1, &_depthTex);
    ::glBindTexture(GL_TEXTURE_2D, _depthTex);
    g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_DEPTH_COMPONENT24, width, height);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

    g->glGenFramebuffers(1, &_depthFbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _depthFbo);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, _depthTex, 0);
    ::glDrawBuffer(GL_NONE);
    ::glReadBuffer(GL_NONE);
    const GLenum status = g->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        destroyHiZ(g);
        return false;
    }
    _depthW = width;
    _depthH = height;

    // R32F pyramid: depth textures cannot be image units, so the reduction
    // runs on colour textures. 8 levels cover up to 8K-wide viewports.
    ::glGenTextures(8, _hizTex);
    int w = width, h = height;
    int levels = 0;
    while (levels < 8)
    {
        ::glBindTexture(GL_TEXTURE_2D, _hizTex[levels]);
        g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_R32F, std::max(w, 1), std::max(h, 1));
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        ++levels;
        if (w <= 1 && h <= 1) break;
        w = std::max(1, w / 2);
        h = std::max(1, h / 2);
    }
    ::glBindTexture(GL_TEXTURE_2D, 0);

    _hizW = width;
    _hizH = height;
    _hizLevels = levels;
    _hizReady = false;
    return true;
}

void Pipeline::renderSsao(osg::GLExtensions* g, int width, int height,
                          const float viewProj[16], const float cameraPos[3])
{
    const SharedPrograms& s = sharedPrograms();
    if (!s.ssao || !s.ssaoQuad || !g->glBindImageTexture) return;
    if (!captureDepth(g, width, height)) return;

    if (_ssaoTex == 0 || _ssaoW != width || _ssaoH != height)
    {
        if (_ssaoTex) ::glDeleteTextures(1, &_ssaoTex);
        ::glGenTextures(1, &_ssaoTex);
        ::glBindTexture(GL_TEXTURE_2D, _ssaoTex);
        g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, width, height);
        // Linear filtering hides the 8x8 compute tiles and the 8-tap pattern.
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        _ssaoW = width;
        _ssaoH = height;
    }

    const glm::mat4 invVP = glm::inverse(glm::make_mat4(viewProj));

    g->glUseProgram(s.ssao);
    using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
    using MakeResidentProc = void (APIENTRY *)(GLuint64);
    using UniformHandleProc = void (APIENTRY *)(GLint, GLuint64);
    static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
    static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
    static auto uniformHandle = reinterpret_cast<UniformHandleProc>(wglGetProcAddress("glUniformHandleui64ARB"));
    const bool useNormalTex = _mrtEnabled && _offscreenTargets && _rt.normalTex != 0;
    if (getTexHandle && makeResident && uniformHandle) {
        GLuint64 hDepth = getTexHandle(_depthTex);
        makeResident(hDepth);
        if (s.uSsaoDepth >= 0) uniformHandle(s.uSsaoDepth, hDepth);
        GLuint64 hNorm = (useNormalTex ? getTexHandle(_rt.normalTex) : hDepth);
        if (useNormalTex) makeResident(hNorm);
        if (s.uSsaoNormal >= 0) uniformHandle(s.uSsaoNormal, hNorm);
    } else {
        g->glActiveTexture(GL_TEXTURE0);
        ::glBindTexture(GL_TEXTURE_2D, _depthTex);
        if (s.uSsaoDepth >= 0) g->glUniform1i(s.uSsaoDepth, 0);
        g->glActiveTexture(GL_TEXTURE1);
        ::glBindTexture(GL_TEXTURE_2D, useNormalTex ? _rt.normalTex : 0);
        if (s.uSsaoNormal >= 0) g->glUniform1i(s.uSsaoNormal, 1);
    }
    if (s.uSsaoUseNormalTex >= 0) g->glUniform1i(s.uSsaoUseNormalTex, useNormalTex ? 1 : 0);
    if (s.uSsaoInvViewProj >= 0)
        g->glUniformMatrix4fv(s.uSsaoInvViewProj, 1, GL_FALSE, &invVP[0][0]);
    if (s.uSsaoSize >= 0)
        g->glUniform2f(s.uSsaoSize, static_cast<float>(width), static_cast<float>(height));
    if (s.uSsaoCameraPos >= 0) g->glUniform3fv(s.uSsaoCameraPos, 1, cameraPos);
    if (s.uSsaoRadius >= 0) g->glUniform1f(s.uSsaoRadius, _ssaoRadius);
    if (s.uSsaoIntensity >= 0) g->glUniform1f(s.uSsaoIntensity, 1.0f);
    // focal = viewportHeight / (2 tan(fov/2)); for a ZO perspective matrix
    // m[5] = 1/tan(fov/2), so focal = 0.5 * height * m[5].
    if (s.uSsaoPixelScale >= 0)
        g->glUniform1f(s.uSsaoPixelScale, 0.5f * static_cast<float>(height) * viewProj[5]);
    g->glBindImageTexture(0, _ssaoTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
    g->glDispatchCompute((static_cast<GLuint>(width) + 7) / 8,
                         (static_cast<GLuint>(height) + 7) / 8, 1);
    g->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

    // Composite: multiply the finished frame by the AO factor. DST_COLOR /
    // ZERO gives dst = src * dst without an offscreen color target.
    g->glUseProgram(s.ssaoQuad);
    {
        using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
        using MakeResidentProc = void (APIENTRY *)(GLuint64);
        using UniformHandleProc = void (APIENTRY *)(GLint, GLuint64);
        static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
        static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
        static auto uniformHandle = reinterpret_cast<UniformHandleProc>(wglGetProcAddress("glUniformHandleui64ARB"));
        if (getTexHandle && makeResident && uniformHandle && s.uSsaoAo >= 0) {
            GLuint64 h = getTexHandle(_ssaoTex); makeResident(h); uniformHandle(s.uSsaoAo, h);
        } else {
            g->glActiveTexture(GL_TEXTURE0);
            ::glBindTexture(GL_TEXTURE_2D, _ssaoTex);
            if (s.uSsaoAo >= 0) g->glUniform1i(s.uSsaoAo, 0);
        }
    }
    ::glDisable(GL_DEPTH_TEST);
    ::glDepthMask(GL_FALSE);
    ::glEnable(GL_BLEND);
    ::glBlendFunc(GL_DST_COLOR, GL_ZERO);
    if (_emptyVao == 0) g->glGenVertexArrays(1, &_emptyVao);
    g->glBindVertexArray(_emptyVao);
    ::glDrawArrays(GL_TRIANGLES, 0, 3);
    g->glBindVertexArray(0);
    ::glDisable(GL_BLEND);
    ::glDepthMask(GL_TRUE);
    ::glEnable(GL_DEPTH_TEST);
    ::glBindTexture(GL_TEXTURE_2D, 0);
}

bool Pipeline::readSsaoStats(osg::GLExtensions* g, float* outMin, float* outMean,
                             float* outMax)
{
    (void)g;
    if (!_ssaoTex || _ssaoW <= 0 || _ssaoH <= 0) return false;
    std::vector<uint8_t> pixels(static_cast<size_t>(_ssaoW) * _ssaoH, 0);
    ::glBindTexture(GL_TEXTURE_2D, _ssaoTex);
    ::glGetTexImage(GL_TEXTURE_2D, 0, GL_RED, GL_UNSIGNED_BYTE, pixels.data());
    ::glBindTexture(GL_TEXTURE_2D, 0);
    uint32_t lo = 255, hi = 0;
    uint64_t sum = 0;
    for (uint8_t v : pixels)
    {
        lo = std::min<uint32_t>(lo, v);
        hi = std::max<uint32_t>(hi, v);
        sum += v;
    }
    const float inv = 1.0f / (255.0f * static_cast<float>(pixels.size()));
    if (outMin) *outMin = lo / 255.0f;
    if (outMax) *outMax = hi / 255.0f;
    if (outMean) *outMean = static_cast<float>(sum) * inv;
    return true;
}

bool Pipeline::updateHiZ(osg::GLExtensions* g, int width, int height, const float eye[3])
{
    if (!_hizEnabled || !_initialized || width <= 0 || height <= 0)
    {
        _hizReady = false;
        return false;
    }
    // The rescue pass inside render() already rebuilt the pyramid from this
    // frame's depth; skip the duplicate post-render build.
    if (_hizFreshForFrame)
    {
        _hizFreshForFrame = false;
        _hizDirty = false;
        return _hizReady;
    }
    // Build-side gate: the pyramid is a pure function of the depth buffer at
    // the viewpoint it was built from. While the camera holds still and no
    // scene change has invalidated it, the depth buffer is byte-identical and
    // rebuilding is pure waste (profile showed this dominating the frame zone
    // on static viewpoints). The same eye threshold as the use-side gate in
    // cull() is used, so "reuse" and "usable" always agree: we only reuse a
    // pyramid the tile test will actually consume this frame. Any scene
    // mutation (setVisible / uploadSelection / pool swap / chunk reload /
    // resize) sets _hizDirty or invalidates _hizReady, reopening the gate.
    if (_hizReady && _hizBuildEyeValid && !_hizDirty)
    {
        const float dx = eye[0] - _hizBuildEye[0];
        const float dy = eye[1] - _hizBuildEye[1];
        const float dz = eye[2] - _hizBuildEye[2];
        if (dx * dx + dy * dy + dz * dz <= 1e-8f)
        {
            ++_stats.hizReusedFrames;
            return true;
        }
    }
    ++_stats.hizBuildFrames;
    if (_hizTex[0] == 0 || _hizW != width || _hizH != height)
    {
        if (!createHiZ(g, width, height))
        {
            static bool warned = false;
            if (!warned) { std::printf("[hiz] resource creation failed\n"); warned = true; }
            _hizReady = false;
            return false;
        }
    }

    const SharedPrograms& s = sharedPrograms();
    if (!s.hizInit || !s.hizReduce || !s.hizTest)
    {
        _hizReady = false;
        return false;
    }

    // 1. Copy the depth of the frame that was just drawn. The next frame's
    //    tile test reads this pyramid, so Hi-Z always lags one frame - the
    //    standard trade-off, and the reason the test stays conservative.
    if (!captureDepth(g, width, height))
    {
        _hizReady = false;
        return false;
    }

    static const bool debugHiZ = std::getenv("FVM_HIZ_DEBUG") != nullptr;
    if (debugHiZ)
    {
        static int dbgFrames = 0;
        if (++dbgFrames == 30)
        {
            // Verify the blit actually copied scene depth (not a cleared
            // buffer): sample the whole depth texture once and report the
            // range, plus any GL error left by the blit path.
            std::vector<float> depth(static_cast<size_t>(width) * height, 0.0f);
            ::glBindTexture(GL_TEXTURE_2D, _depthTex);
            ::glGetTexImage(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT, GL_FLOAT, depth.data());
            float lo = 1e30f, hi = -1e30f;
            for (float d : depth) { lo = std::min(lo, d); hi = std::max(hi, d); }
            const float center = depth[static_cast<size_t>(height / 2) * width + width / 2];
            const float quarter = depth[static_cast<size_t>(height / 4) * width + width / 4];
            std::printf("[hiz] depth range=[%.4f, %.4f] center=%.4f q=%.4f glerr=0x%x\n",
                        lo, hi, center, quarter, ::glGetError());
        }
    }

    // 2. depth -> R32F level 0.
    g->glUseProgram(s.hizInit);
    {
        using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
        using MakeResidentProc = void (APIENTRY *)(GLuint64);
        using UniformHandleProc = void (APIENTRY *)(GLint, GLuint64);
        static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
        static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
        static auto uniformHandle = reinterpret_cast<UniformHandleProc>(wglGetProcAddress("glUniformHandleui64ARB"));
        if (getTexHandle && makeResident && uniformHandle && s.uHizDepth >= 0) {
            GLuint64 h = getTexHandle(_depthTex); makeResident(h); uniformHandle(s.uHizDepth, h);
        } else {
            g->glActiveTexture(GL_TEXTURE0);
            ::glBindTexture(GL_TEXTURE_2D, _depthTex);
            if (s.uHizDepth >= 0) g->glUniform1i(s.uHizDepth, 0);
        }
    }
    g->glBindImageTexture(0, _hizTex[0], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
    if (s.uHizSize >= 0) g->glUniform2i(s.uHizSize, width, height);
    g->glDispatchCompute((static_cast<GLuint>(width) + 7) / 8,
                         (static_cast<GLuint>(height) + 7) / 8, 1);
    g->glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);

    // 3. max-reduce up the pyramid.
    g->glUseProgram(s.hizReduce);
    int sw = width, sh = height;
    for (int level = 1; level < _hizLevels; ++level)
    {
        const int dw = std::max(1, sw / 2);
        const int dh = std::max(1, sh / 2);
        g->glBindImageTexture(0, _hizTex[level - 1], 0, GL_FALSE, 0, GL_READ_ONLY, GL_R32F);
        g->glBindImageTexture(1, _hizTex[level], 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R32F);
        if (s.uHizSrcSize >= 0) g->glUniform2i(s.uHizSrcSize, sw, sh);
        g->glDispatchCompute((static_cast<GLuint>(dw) + 7) / 8,
                             (static_cast<GLuint>(dh) + 7) / 8, 1);
        g->glMemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        sw = dw;
        sh = dh;
    }
    ::glBindTexture(GL_TEXTURE_2D, 0);
    _hizBuildEye[0] = eye[0];
    _hizBuildEye[1] = eye[1];
    _hizBuildEye[2] = eye[2];
    _hizBuildEyeValid = true;
    _hizReady = true;
    _hizDirty = false;

    // Debug: FVM_HIZ_DEBUG=1 prints the tile-visibility outcome once a
    // second (the readback stalls, so it never runs in normal operation).
    if (debugHiZ)
    {
        static int counter = 0;
        if (++counter % 60 == 0 && _buffers.tileCount > 0)
        {
            std::vector<uint32_t> flags(_buffers.tileCount, 0);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.tileVisibleSsbo);
            g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                                  static_cast<GLsizeiptr>(_buffers.tileCount * sizeof(uint32_t)),
                                  flags.data());
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            uint32_t visibleTiles = 0;
            for (uint32_t f : flags) visibleTiles += f ? 1u : 0u;
            std::printf("[hiz] levels=%d tiles=%zu visible=%u culled=%zu\n",
                        _hizLevels, _buffers.tileCount, visibleTiles,
                        _buffers.tileCount - visibleTiles);
        }
    }
    return true;
}



// ---------------------------------------------------------------------------
// PickTarget
// ---------------------------------------------------------------------------

bool PickTarget::initialize(osg::GLExtensions* g, int width, int height, std::string* error)
{
    // The window size drives the pick projection; the render target itself
    // is a single texel.
    _width = width;
    _height = height;
    _fboWidth = 1;
    _fboHeight = 1;

    g->glGenFramebuffers(1, &_fbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);

    ::glGenTextures(1, &_color);
    ::glBindTexture(GL_TEXTURE_2D, _color);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, 1, 1, 0,
                   GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_TEXTURE_2D, _color, 0);

    g->glGenRenderbuffers(1, &_depth);
    g->glBindRenderbuffer(GL_RENDERBUFFER, _depth);
    g->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, 1, 1);
    g->glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                 GL_RENDERBUFFER, _depth);

    const GLenum status = g->glCheckFramebufferStatus(GL_FRAMEBUFFER);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (status != GL_FRAMEBUFFER_COMPLETE)
    {
        if (error) *error = "pick FBO incomplete: " + std::to_string(status);
        return false;
    }
    if (error) error->clear();
    return true;
}

void PickTarget::bind(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    const GLenum buffers[1] = {GL_COLOR_ATTACHMENT0};
    g->glDrawBuffers(1, buffers);
}

void PickTarget::unbind(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

uint32_t PickTarget::read(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    uint32_t value = 0;
    ::glReadPixels(0, 0, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &value);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return value;
}

float PickTarget::readDepth(osg::GLExtensions* g)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    float depth = 1.0f;
    ::glReadPixels(0, 0, 1, 1, GL_DEPTH_COMPONENT, GL_FLOAT, &depth);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return depth;
}

void PickTarget::destroy(osg::GLExtensions* g)
{
    if (_fbo) g->glDeleteFramebuffers(1, &_fbo);
    if (_color) ::glDeleteTextures(1, &_color);
    if (_depth) g->glDeleteRenderbuffers(1, &_depth);
    _fbo = _color = _depth = 0;
}

// ---------------------------------------------------------------------------
// PropertyQuery
// ---------------------------------------------------------------------------

PropertyQuery::PropertyQuery(const fvm::Model& model) : _model(model) {}

bool PropertyQuery::has(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return false;
    return instances[instanceId].propertyId < _model.propertyCount();
}

std::string_view PropertyQuery::name(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return {};
    return _model.properties().name(instances[instanceId].propertyId);
}

bool PropertyQuery::getValue(uint32_t instanceId, std::string_view key,
                              std::string_view* out) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return false;
    return _model.properties().find(instances[instanceId].propertyId, key, out);
}

size_t PropertyQuery::valueCount(uint32_t instanceId) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return 0;
    return _model.properties().valueCount(instances[instanceId].propertyId);
}

fvm::PropertyStore::Value PropertyQuery::value(uint32_t instanceId, size_t index) const
{
    const fvm::Instance* instances = _model.instanceData();
    if (!instances || instanceId >= _model.instanceCount()) return {};
    return _model.properties().value(instances[instanceId].propertyId, index);
}

#ifndef GL_BUFFER_GPU_ADDRESS_NV
#define GL_BUFFER_GPU_ADDRESS_NV 0x8F1D
#endif
#ifndef GL_SHADER_STORAGE_BUFFER
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#endif
static void makeBufferResidentIfSupported(bool supported, GLuint buffer, uint64_t* outAddr)
{
    if (outAddr) *outAddr = 0;
    if (!supported || !buffer) return;
    using BindBufProc = void (APIENTRY *)(GLenum, GLuint);
    using MakeResidentProc = void (APIENTRY *)(GLenum, GLenum);
    using GetAddrProc = void (APIENTRY *)(GLenum, GLenum, GLuint64*);
    static auto bindBuf = reinterpret_cast<BindBufProc>(wglGetProcAddress("glBindBuffer"));
    static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeBufferResidentNV"));
    static auto getAddr = reinterpret_cast<GetAddrProc>(wglGetProcAddress("glGetBufferParameterui64vNV"));
    if (bindBuf && makeResident && getAddr) {
        bindBuf(GL_SHADER_STORAGE_BUFFER, buffer);
        makeResident(GL_SHADER_STORAGE_BUFFER, GL_READ_WRITE);
        GLuint64 addr = 0;
        getAddr(GL_SHADER_STORAGE_BUFFER, GL_BUFFER_GPU_ADDRESS_NV, &addr);
        bindBuf(GL_SHADER_STORAGE_BUFFER, 0);
        if (outAddr) *outAddr = static_cast<uint64_t>(addr);
        return;
    }
    // fallback to named
    using MakeNamedResident = void (APIENTRY *)(GLuint, GLenum);
    using GetNamedAddr = void (APIENTRY *)(GLuint, GLenum, GLuint64*);
    static auto makeNamedResident = reinterpret_cast<MakeNamedResident>(wglGetProcAddress("glMakeNamedBufferResidentNV"));
    static auto getNamedAddr = reinterpret_cast<GetNamedAddr>(wglGetProcAddress("glGetNamedBufferParameterui64vNV"));
    if (makeNamedResident && getNamedAddr) {
        makeNamedResident(buffer, GL_READ_WRITE);
        GLuint64 addr = 0;
        getNamedAddr(buffer, GL_BUFFER_GPU_ADDRESS_NV, &addr);
        if (outAddr) *outAddr = static_cast<uint64_t>(addr);
    }
}

// A buffer made resident via glMakeBufferResidentNV must be made non-resident
// before deletion; otherwise the driver can keep a stale GPU address and a
// dangling residency entry across the delete/recreate in setInstancePoolSlots
// and across Pipeline::release(). Mirror both the bind-based and DSA paths.
static void makeBufferNonResidentIfSupported(bool supported, GLuint buffer)
{
    if (!supported || !buffer) return;
    using BindBufProc = void (APIENTRY *)(GLenum, GLuint);
    using MakeNonResidentProc = void (APIENTRY *)(GLenum);
    static auto bindBuf = reinterpret_cast<BindBufProc>(wglGetProcAddress("glBindBuffer"));
    static auto makeNonResident = reinterpret_cast<MakeNonResidentProc>(wglGetProcAddress("glMakeBufferNonResidentNV"));
    if (bindBuf && makeNonResident) {
        bindBuf(GL_SHADER_STORAGE_BUFFER, buffer);
        makeNonResident(GL_SHADER_STORAGE_BUFFER);
        bindBuf(GL_SHADER_STORAGE_BUFFER, 0);
        return;
    }
    using MakeNamedNonResident = void (APIENTRY *)(GLuint);
    static auto makeNamedNonResident = reinterpret_cast<MakeNamedNonResident>(wglGetProcAddress("glMakeNamedBufferNonResidentNV"));
    if (makeNamedNonResident) makeNamedNonResident(buffer);
}

void Pipeline::configureInstanceResidency(uint32_t chunkSize, uint32_t maxSlots)
{
    if (chunkSize == 0) chunkSize = 65536u;
    _instResidency.chunkSize = chunkSize;
    _instResidency.chunkCount = (_instSrcCount + chunkSize - 1) / chunkSize;
    _instResidency.slotCount = (maxSlots == 0) ? _instResidency.chunkCount : std::min(maxSlots, _instResidency.chunkCount);
}

void Pipeline::setInstancePoolSlots(uint32_t slots)
{
    // Recreate pool buffer sized to slots (0 = all). Real VRAM cap.
    if (!_initialized) return;
    osg::GLExtensions* g = osg::GLExtensions::Get(0, false);
    if (!g) return;
    const uint32_t cs = _instResidency.chunkSize ? _instResidency.chunkSize : 65536u;
    const uint32_t cc = (_instSrcCount + cs - 1) / cs;
    const uint32_t newSlots = (slots == 0) ? cc : std::min(slots, cc);
    if (newSlots == _instResidency.slotCount && _buffers.instanceSsbo != 0) return;
    const size_t oldPoolBytes = (size_t)_buffers.residentSlots * (size_t)_buffers.chunkSize * sizeof(InstanceRecord);
    const size_t poolBytes = (size_t)newSlots * cs * sizeof(InstanceRecord);
    // Pool contents are about to be reset (page table -> -1): the cached
    // pyramid described the old residency and must be rebuilt once refilled.
    _hizDirty = true;
    // The old pool was made resident at init/rebuild; make it non-resident
    // before deletion so the driver drops the stale GPU address. The new pool
    // is re-made resident below.
    makeBufferNonResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo);
    _instanceBufferAddr = 0;
    if (_buffers.instanceSsbo) g->glDeleteBuffers(1, &_buffers.instanceSsbo);
    _buffers.instanceSsbo = 0;
    g->glGenBuffers(1, &_buffers.instanceSsbo);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
    g->glBufferData(GL_SHADER_STORAGE_BUFFER, poolBytes, nullptr, GL_DYNAMIC_DRAW);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    _buffers.chunkSize = cs;
    _buffers.chunkCount = cc;
    _buffers.residentSlots = newSlots;
    if (_buffers.glBufferBytes >= oldPoolBytes) _buffers.glBufferBytes = _buffers.glBufferBytes - oldPoolBytes + poolBytes;
    else _buffers.glBufferBytes = poolBytes;
    _instResidency.chunkSize = cs;
    _instResidency.chunkCount = cc;
    _instResidency.slotCount = newSlots;
    _instResidency.slotOfChunk.assign(cc, -1);
    _instResidency.chunkOfSlot.assign(newSlots, -1);
    _instResidency.lastUse.assign(cc, 0);
    _instResidency.tick = 0;
    // reset page table
    std::vector<int32_t> pt(cc, -1);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pageTableSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, pt.size()*sizeof(int32_t), pt.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo, &_instanceBufferAddr);
    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.pageTableSsbo, &_pageTableBufferAddr);
}

bool Pipeline::initGeometrySlab(osg::GLExtensions* g, uint32_t chunkGeomCount, uint32_t maxSlots)
{
    configureGeometrySlab(chunkGeomCount, maxSlots);
    if (!_geomResidency.chunked || _geomResidency.chunkCount == 0) return false;
    // Compute slab slot sizes.
    uint32_t maxV=0,maxI=0,maxE=0;
    for (auto& c:_geomChunks){ maxV=std::max(maxV,c.vertexCount); maxI=std::max(maxI,c.indexCount); maxE=std::max(maxE,c.edgeCount); }
    if (maxV==0) maxV=1;
    const size_t slotVBytes = (size_t)maxV * 6;
    const size_t slotNBytes = (size_t)maxV * 2;
    const size_t slotIBytes = (size_t)std::max<uint32_t>(1,maxI) * sizeof(uint32_t);
    const size_t slotEBytes = (size_t)std::max<uint32_t>(1,maxE) * sizeof(uint32_t);
    // UV slab: same slot layout as positions (2 floats per vertex). Managed
    // here so texture sampling stays valid when geometry residency is chunked.
    const bool hasUv = _buffers.uvVbo != 0;
    const size_t slotUVBytes = (size_t)maxV * 2 * sizeof(float);
    const size_t totalV = (size_t)_geomResidency.slotCount * slotVBytes;
    const size_t totalN = (size_t)_geomResidency.slotCount * slotNBytes;
    const size_t totalI = (size_t)_geomResidency.slotCount * slotIBytes;
    const size_t totalE = (size_t)_geomResidency.slotCount * slotEBytes;
    const size_t totalUV = hasUv ? (size_t)_geomResidency.slotCount * slotUVBytes : 0;

    // Replace full-size geometry buffers with slab-sized buffers.
    const size_t oldGeomBytes = (size_t)_model.positionBytes() + _model.normalBytes() + _model.indexBytes() + (_model.hasEdges() ? _model.edgeBytes() : 0);
    destroyGeometryBuffers(g, &_buffers);
    _buffers.hasEdges = _model.hasEdges() && _model.edgeBytes() > 0;

    auto makeEmpty = [&](unsigned int target, size_t bytes) -> unsigned int {
        unsigned int b=0; g->glGenBuffers(1,&b); g->glBindBuffer(target,b);
        g->glBufferData(target, (GLsizeiptr)bytes, nullptr, GL_STATIC_DRAW);
        g->glBindBuffer(target,0); return b;
    };
    if (hasUv)
    {
        // Replace the full-size UV buffer with the slab-sized one.
        g->glDeleteBuffers(1, &_buffers.uvVbo);
        _buffers.uvVbo = 0;
    }
    _buffers.positionVbo = makeEmpty(GL_ARRAY_BUFFER, totalV);
    _buffers.normalVbo   = makeEmpty(GL_ARRAY_BUFFER, totalN);
    _buffers.ebo         = makeEmpty(GL_ELEMENT_ARRAY_BUFFER, totalI);
    if (_buffers.hasEdges) _buffers.edgeEbo = makeEmpty(GL_ELEMENT_ARRAY_BUFFER, totalE);
    if (hasUv) _buffers.uvVbo = makeEmpty(GL_ARRAY_BUFFER, totalUV);

    g->glGenVertexArrays(1, &_buffers.vao);
    g->glBindVertexArray(_buffers.vao);
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
    if (_buffers.uvVbo)
    {
        g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.uvVbo);
        g->glEnableVertexAttribArray(9);
        g->glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, 8, reinterpret_cast<void*>(0));
    }
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBindVertexArray(0);
    if (_buffers.hasEdges && _buffers.edgeEbo) {
        g->glGenVertexArrays(1, &_buffers.edgeVao);
        g->glBindVertexArray(_buffers.edgeVao);
        g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.edgeEbo);
        g->glBindVertexArray(0);
    }
    // destroyGeometryBuffers above deleted the gather buffers/VAOs; rebuild
    // them against the slab buffers or the draw falls back to a vertex path
    // whose baseInstance meaning disagrees with the main commands.
    rebuildGatherBuffers(g, &_buffers);

    _geomResidency.slabVertexBytes = totalV + totalN + totalUV;
    _geomResidency.slabIndexBytes = totalI + totalE;
    _geomResidency.bytes = totalV + totalN + totalUV + totalI + totalE;
    _geomResidency.resident = true;
    _geomResidency.residentChunkCount = 0;
    // Fix budget accounting (upload() counted full-size geometry).
    if (_buffers.glBufferBytes >= oldGeomBytes) _buffers.glBufferBytes -= oldGeomBytes;
    _buffers.glBufferBytes += _geomResidency.bytes;

    // Invalidate every geometry record: the slab replaced the full-size
    // buffers, so the previously uploaded offsets are meaningless until a
    // chunk is (re)loaded and patchCmdBuf rewrites them. The cull shader
    // skips geometries with count == 0, so a stale record can never draw
    // another chunk's mesh.
    {
        const uint32_t zero = 0;
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
        for (size_t gi = 0; gi < _buffers.geometryCount; ++gi)
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(gi * sizeof(GeometryRecord) + sizeof(uint32_t)),
                               sizeof(uint32_t), &zero);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    // Load initial chunks (up to slot count).
    const uint32_t preload = std::min(_geomResidency.chunkCount, _geomResidency.slotCount);
    for (uint32_t c = 0; c < preload; ++c) ensureGeometryChunkResident(g, c);
    std::fprintf(stderr, "[geom-slab] chunks=%u slots=%u chunkGeom=%u maxV=%u maxI=%u slabMB=%.2f\n",
        _geomResidency.chunkCount, _geomResidency.slotCount, _geomResidency.chunkGeom, maxV, maxI,
        (double)_geomResidency.bytes / (1024.0*1024.0));
    return true;
}

void Pipeline::configureGeometrySlab(uint32_t chunkGeomCount, uint32_t maxSlots)
{
    _geomResidency.chunked = false;
    _geomChunks.clear();
    _geomRecordsOrig.clear();
    _geomResidency.slotOfChunk.clear();
    _geomResidency.chunkOfSlot.clear();
    _geomResidency.lastUse.clear();
    _geomResidency.chunkGeom = std::max<uint32_t>(1, chunkGeomCount);
    const uint32_t G = _model.geometryCount();
    if (G == 0) return;
    const uint32_t cc = (G + _geomResidency.chunkGeom - 1) / _geomResidency.chunkGeom;
    _geomResidency.chunkCount = cc;
    _geomResidency.slotCount = std::min<uint32_t>(cc, std::max<uint32_t>(1, maxSlots));
    _geomChunks.resize(cc);
    // Capture original records/commands from CPU side by rebuilding from model.
    _geomRecordsOrig.resize(G);
    // Build per-geom original records (same as upload()).
    for (uint32_t gix = 0; gix < G; ++gix) {
        const auto gv = _model.geometry(gix);
        GeometryRecord rec{};
        rec.firstIndex = static_cast<uint32_t>(gv.indices - _model.indicesBase());
        rec.count = static_cast<uint32_t>(gv.indexCount);
        rec.baseVertex = static_cast<uint32_t>((gv.positions - _model.positionsBase()) / 3);
        rec.padding = 0;
        rec.min[0]=gv.min[0]; rec.min[1]=gv.min[1]; rec.min[2]=gv.min[2]; rec.min[3]=0;
        rec.extent[0]=gv.extent[0]; rec.extent[1]=gv.extent[1]; rec.extent[2]=gv.extent[2]; rec.extent[3]=0;
        _geomRecordsOrig[gix]=rec;
    }
    for (uint32_t c=0;c<cc;++c){
        GeomChunkInfo ci{}; ci.firstGeom=c*_geomResidency.chunkGeom; ci.geomCount=std::min(_geomResidency.chunkGeom, G-ci.firstGeom);
        // derive vertex/index/edge ranges from source geometries (contiguous by construction)
        const auto g0=_model.geometry(ci.firstGeom);
        const auto g1=_model.geometry(ci.firstGeom+ci.geomCount-1);
        ci.vertexStart = static_cast<uint32_t>((g0.positions - _model.positionsBase()) / 3);
        const uint32_t v1 = static_cast<uint32_t>((g1.positions - _model.positionsBase()) / 3);
        ci.vertexCount = (v1 + (uint32_t)g1.positionCount) - ci.vertexStart;
        ci.indexStart = static_cast<uint32_t>(g0.indices - _model.indicesBase());
        const uint32_t i1 = static_cast<uint32_t>(g1.indices - _model.indicesBase());
        ci.indexCount = (i1 + (uint32_t)g1.indexCount) - ci.indexStart;
        ci.edgeStart = (g0.edges && _model.edgesBase()) ? static_cast<uint32_t>(g0.edges - _model.edgesBase()) : 0;
        const uint32_t e1 = (g1.edges && _model.edgesBase()) ? static_cast<uint32_t>(g1.edges - _model.edgesBase()) : 0;
        ci.edgeCount = (e1 + (uint32_t)g1.edgeCount * 2u) - ci.edgeStart;
        _geomChunks[c]=ci;
    }
    _geomResidency.slotOfChunk.assign(cc, -1);
    _geomResidency.chunkOfSlot.assign(_geomResidency.slotCount, -1);
    _geomResidency.lastUse.assign(cc, 0);
    _geomResidency.tick = 0;
    _geomResidency.residentChunkCount = 0;
    _geomResidency.chunked = true;

    // Precompute tile -> unique geometry chunk ids once. Every per-frame
    // activation scan then touches chunks per tile, not instances per tile.
    _tileChunks.clear();
    if (_tileSrc && _instSrc && _tileSrcCount > 0)
    {
        _tileChunks.resize(_tileSrcCount);
        for (size_t t = 0; t < _tileSrcCount; ++t)
        {
            std::vector<uint32_t>& list = _tileChunks[t];
            const auto& tr = _tileSrc[t];
            for (uint32_t i = 0; i < tr.instanceCount; ++i)
            {
                const uint32_t gi = _instSrc[tr.instanceOffset + i].geometryId;
                list.push_back(gi / _geomResidency.chunkGeom);
            }
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
        }
    }
}

bool Pipeline::ensureGeometryChunkResident(osg::GLExtensions* g, uint32_t chunkIdx)
{
    if (!_geomResidency.chunked || chunkIdx >= _geomResidency.chunkCount) return !_geomResidency.chunked;
    if (_geomResidency.slotOfChunk[chunkIdx] >= 0) { _geomResidency.lastUse[chunkIdx] = _geomResidency.tick; return true; }
    // find free slot or evict LRU
    int slot = -1;
    for (uint32_t s=0;s<_geomResidency.slotCount;++s) { if (_geomResidency.chunkOfSlot[s] < 0) { slot=(int)s; break; } }
    if (slot < 0) {
        // Priority-aware LRU: evict the lowest scheduler priority first (the
        // chunk the current view cares about least), oldest use as tie-break.
        // With no priority information every entry is 0 and this is plain LRU.
        uint32_t victim=UINT32_MAX; uint64_t best=UINT64_MAX; float bestPrio=0.0f;
        for (uint32_t c=0;c<_geomResidency.chunkCount;++c){
            if(_geomResidency.slotOfChunk[c]<0) continue;
            if(_geomResidency.lastUse[c]==_geomResidency.tick) continue;
            const float pr = c < _geomResidency.chunkPriority.size() ? _geomResidency.chunkPriority[c] : 0.0f;
            if (victim==UINT32_MAX || pr < bestPrio || (pr == bestPrio && _geomResidency.lastUse[c] < best)) {
                victim=c; best=_geomResidency.lastUse[c]; bestPrio=pr;
            }
        }
        if (victim==UINT32_MAX) return false;
        slot = _geomResidency.slotOfChunk[victim];
        _geomResidency.slotOfChunk[victim] = -1;
        _geomResidency.chunkOfSlot[slot] = -1;
        if (_geomResidency.residentChunkCount>0) --_geomResidency.residentChunkCount;
        ++_geomResidency.evictions;
        ++_geomResidency.evictionsThisFrame;
        // Geometry content changed: a static-camera cached Hi-Z pyramid can
        // no longer be trusted (the evicted mesh may reappear elsewhere).
        _hizDirty = true;
        // Invalidate the evicted chunk's geometries: the slot's data now
        // belongs to another chunk, so a stale GeometryRecord would draw the
        // wrong mesh. The cull shader skips geometries with count == 0, and a
        // later reload rewrites the record (patchCmdBuf) with a valid count.
        const auto& evicted = _geomChunks[victim];
        const uint32_t zero = 0;
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
        for (uint32_t gi = evicted.firstGeom; gi < evicted.firstGeom + evicted.geomCount; ++gi)
        {
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(gi * sizeof(GeometryRecord) + sizeof(uint32_t)),
                               sizeof(uint32_t), &zero);
        }
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    const auto& ci = _geomChunks[chunkIdx];
    // Slot layout: slot s owns the same max-sized region per chunk? Use per-chunk dedicated offset = chunkIdx in full buffer? No.
    // Real VRAM-bound slab: use fixed slot regions sized to max chunk.
    // Compute max chunk sizes.
    uint32_t maxV=0,maxI=0,maxE=0; for(auto& c:_geomChunks){ maxV=std::max(maxV,c.vertexCount); maxI=std::max(maxI,c.indexCount); maxE=std::max(maxE,c.edgeCount);}
    const size_t slotVBytes = (size_t)maxV * 6; // int16*3
    const size_t slotNBytes = (size_t)maxV * 2; // int8*2
    const size_t slotIBytes = (size_t)maxI * sizeof(uint32_t);
    const size_t slotEBytes = (size_t)maxE * sizeof(uint32_t);
    const size_t vDst = (size_t)slot * slotVBytes;
    const size_t nDst = (size_t)slot * slotNBytes;
    const size_t iDst = (size_t)slot * slotIBytes;
    const size_t eDst = (size_t)slot * slotEBytes;
    // Upload source ranges into slot.
    const uint8_t* posBase = reinterpret_cast<const uint8_t*>(_model.positionsBase());
    const uint8_t* nrmBase = reinterpret_cast<const uint8_t*>(_model.normalsBase());
    const uint8_t* idxBase = reinterpret_cast<const uint8_t*>(_model.indicesBase());
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)vDst, (GLsizeiptr)((size_t)ci.vertexCount*6), posBase + (size_t)ci.vertexStart*6);
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)nDst, (GLsizeiptr)((size_t)ci.vertexCount*2), nrmBase + (size_t)ci.vertexStart*2);
    // UV slab for this chunk (same slot layout as positions, 2 floats/vertex).
    if (_buffers.uvVbo && _model.hasUvs() && _model.uvData()) {
        const uint8_t* uvBase = reinterpret_cast<const uint8_t*>(_model.uvData());
        const size_t uvDst = (size_t)slot * ((size_t)maxV * 2 * sizeof(float));
        g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.uvVbo);
        g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)uvDst,
                           (GLsizeiptr)((size_t)ci.vertexCount * 2 * sizeof(float)),
                           uvBase + (size_t)ci.vertexStart * 2 * sizeof(float));
    }
    g->glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)iDst, (GLsizeiptr)((size_t)ci.indexCount*sizeof(uint32_t)), idxBase + (size_t)ci.indexStart*sizeof(uint32_t));
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    if (_buffers.edgeEbo && _model.hasEdges() && _model.edgesBase()) {
        const uint8_t* eBase = reinterpret_cast<const uint8_t*>(_model.edgesBase());
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.edgeEbo);
        g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)eDst, (GLsizeiptr)((size_t)ci.edgeCount*sizeof(uint32_t)), eBase + (size_t)ci.edgeStart*sizeof(uint32_t));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }
    // Remap geometry records for this chunk.
    std::vector<GeometryRecord> recs(ci.geomCount);
    for (uint32_t i=0;i<ci.geomCount;++i){
        const uint32_t gi = ci.firstGeom+i;
        recs[i]=_geomRecordsOrig[gi];
        const uint32_t vDelta = _geomRecordsOrig[gi].baseVertex - ci.vertexStart;
        const uint32_t iDelta = _geomRecordsOrig[gi].firstIndex - ci.indexStart;
        recs[i].baseVertex = (uint32_t)((size_t)slot*maxV + vDelta);
        recs[i].firstIndex = (uint32_t)((size_t)slot*maxI + iDelta);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(GeometryRecord)), (GLsizeiptr)(recs.size()*sizeof(GeometryRecord)), recs.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // Remap commands for this chunk (main and pick command buffers; all slots).
    // Commands layout: [0..G) tris, [G..2G) edges, [2G] proxy.
    auto patchCmdBuf=[&](unsigned int buf){
        if(!buf) return;
        std::vector<DrawElementsIndirectCommand> cmds(ci.geomCount);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
        // read existing commands for this chunk
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(DrawElementsIndirectCommand)), (GLsizeiptr)(cmds.size()*sizeof(DrawElementsIndirectCommand)), cmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){ cmds[i].baseVertex=recs[i].baseVertex; cmds[i].firstIndex=recs[i].firstIndex; }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(DrawElementsIndirectCommand)), (GLsizeiptr)(cmds.size()*sizeof(DrawElementsIndirectCommand)), cmds.data());
        // edge commands
        std::vector<DrawElementsIndirectCommand> ecmds(ci.geomCount);
        const size_t edgeOff = (_model.geometryCount() + ci.firstGeom) * sizeof(DrawElementsIndirectCommand);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)edgeOff, (GLsizeiptr)(ecmds.size()*sizeof(DrawElementsIndirectCommand)), ecmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){
            const auto gv=_model.geometry(ci.firstGeom+i);
            const uint32_t edgeOffGeom = (gv.edges && _model.edgesBase()) ? static_cast<uint32_t>(gv.edges - _model.edgesBase()) : ci.edgeStart;
            const uint32_t eDelta = edgeOffGeom - ci.edgeStart;
            ecmds[i].baseVertex=recs[i].baseVertex;
            ecmds[i].firstIndex=(uint32_t)((size_t)slot*maxE + eDelta);
        }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)edgeOff, (GLsizeiptr)(ecmds.size()*sizeof(DrawElementsIndirectCommand)), ecmds.data());
        // Rescue triangle segment: mirrors the pass-1 triangles, so the same
        // slab remap (baseVertex/firstIndex) applies.
        std::vector<DrawElementsIndirectCommand> rcmds(ci.geomCount);
        const size_t rescueOff = (_buffers.rescueTriangleCommandIndex() + ci.firstGeom) * sizeof(DrawElementsIndirectCommand);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)rescueOff, (GLsizeiptr)(rcmds.size()*sizeof(DrawElementsIndirectCommand)), rcmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){ rcmds[i].baseVertex=recs[i].baseVertex; rcmds[i].firstIndex=recs[i].firstIndex; }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)rescueOff, (GLsizeiptr)(rcmds.size()*sizeof(DrawElementsIndirectCommand)), rcmds.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    };
    for(int k=0;k<UploadedBuffers::kFrameRingSlots;++k) patchCmdBuf(_buffers.commandSsbo[k]);
    patchCmdBuf(_buffers.pickCommandSsbo);

    _geomResidency.slotOfChunk[chunkIdx]=slot;
    _geomResidency.chunkOfSlot[slot]=(int32_t)chunkIdx;
    _geomResidency.lastUse[chunkIdx]=_geomResidency.tick;
    ++_geomResidency.loads;
    ++_geomResidency.loadsThisFrame;
    ++_geomResidency.residentChunkCount;
    _geomResidency.slabVertexBytes = (size_t)_geomResidency.slotCount * slotVBytes;
    _geomResidency.slabIndexBytes = (size_t)_geomResidency.slotCount * slotIBytes;
    return true;
}

size_t Pipeline::geometrySlabSlotBytes() const
{
    uint32_t maxV = 0, maxI = 0, maxE = 0;
    for (const auto& c : _geomChunks)
    {
        maxV = std::max(maxV, c.vertexCount);
        maxI = std::max(maxI, c.indexCount);
        maxE = std::max(maxE, c.edgeCount);
    }
    if (maxV == 0) return 0;
    return static_cast<size_t>(maxV) * 6 + static_cast<size_t>(maxV) * 2 +
           static_cast<size_t>(std::max(maxI, 1u)) * sizeof(uint32_t) +
           static_cast<size_t>(std::max(maxE, 1u)) * sizeof(uint32_t);
}

uint32_t Pipeline::ensureGeometryForActive(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation)
{
    if (!_geomResidency.chunked) return 0;
    FVM_SCOPED_TIMER("geom_active");
    ++_geomResidency.tick;
    _geomResidency.loadsThisFrame = 0;
    _geomResidency.evictionsThisFrame = 0;
    _geomResidency.scanItemsThisFrame = 0;
    uint32_t loaded=0;
    // Simple: ensure all chunks that contain any geometry referenced by active instances.
    // Minimal safe: load all chunks (small models) / or load based on geometry ids present.
    // We approximate by loading chunks for active tiles via tile->instance range -> geometry ids.
    std::vector<uint8_t> need(_geomResidency.chunkCount, 0);
    // Cross-module priority: the highest scheduler priority among the active
    // tiles that reference a chunk decides its load order, so the chunks the
    // user is actually looking at become resident first under a slot cap.
    // Stored on the residency manager: the eviction policy consumes it too.
    std::vector<float>& chunkPriority = _geomResidency.chunkPriority;
    if (chunkPriority.size() != _geomResidency.chunkCount)
        chunkPriority.assign(_geomResidency.chunkCount, 0.0f);
    std::fill(chunkPriority.begin(), chunkPriority.end(), 0.0f);
    const bool hasTilePriority = _tileLoadPriority.size() >= _tileSrcCount;
    if (_tileSrc && _tileSrcCount>0 && _instSrc && _tileChunks.size() == _tileSrcCount) {
        // Precomputed mapping: O(active tiles x chunks per tile).
        for (size_t t=0; t<tileActivation.size() && t<_tileSrcCount; ++t) {
            if (!tileActivation[t]) continue;
            const float prio = hasTilePriority ? _tileLoadPriority[t] : 0.0f;
            for (uint32_t c : _tileChunks[t]) {
                ++_geomResidency.scanItemsThisFrame;
                if (c < need.size()) { need[c]=1; chunkPriority[c]=std::max(chunkPriority[c], prio); }
            }
        }
    } else if (_tileSrc && _tileSrcCount>0 && _instSrc) {
        // Fallback (mapping not built): per-instance scan.
        for (size_t t=0; t<tileActivation.size() && t<_tileSrcCount; ++t) {
            if (!tileActivation[t]) continue;
            const float prio = hasTilePriority ? _tileLoadPriority[t] : 0.0f;
            const auto& tr=_tileSrc[t];
            for (uint32_t i=0;i<tr.instanceCount;++i){
                ++_geomResidency.scanItemsThisFrame;
                uint32_t gi=_instSrc[tr.instanceOffset+i].geometryId;
                uint32_t c=gi/_geomResidency.chunkGeom;
                if(c<need.size()) { need[c]=1; chunkPriority[c]=std::max(chunkPriority[c], prio); }
            }
        }
    } else {
        for(auto &v:need) v=1;
    }
    // Load order: scheduler priority descending, then chunk id.
    std::vector<uint32_t> loadOrder;
    loadOrder.reserve(_geomResidency.chunkCount);
    for(uint32_t c=0;c<_geomResidency.chunkCount;++c)
        if(need[c]) loadOrder.push_back(c);
    std::sort(loadOrder.begin(), loadOrder.end(), [&](uint32_t a, uint32_t b){
        if (chunkPriority[a] != chunkPriority[b]) return chunkPriority[a] > chunkPriority[b];
        return a < b;
    });
    // Per-frame load budget (0 = unlimited): load only the allowed number of
    // NEW chunks; the rest keep using the shader's missing-chunk fallback
    // until a later frame.
    uint32_t remaining = _geomResidency.maxLoadsPerFrame;
    for(uint32_t c : loadOrder){
        if(_geomResidency.slotOfChunk[c]<0){
            if (_geomResidency.maxLoadsPerFrame > 0)
            {
                if (remaining == 0) break;
                --remaining;
            }
            ++loaded;
        }
        ensureGeometryChunkResident(g,c);
    }
    return loaded;
}

void Pipeline::evictGeometryBuffers(osg::GLExtensions* g)
{
    if (!_initialized) return;
    if (_geomResidency.chunked) {
        // Evict all chunk slots (keep slab buffers allocated for reuse).
        for (uint32_t c=0;c<_geomResidency.chunkCount;++c) _geomResidency.slotOfChunk[c] = -1;
        for (uint32_t s=0;s<_geomResidency.slotCount;++s) _geomResidency.chunkOfSlot[s] = -1;
        _geomResidency.residentChunkCount = 0;
        _geomResidency.resident = false;
        ++_geomResidency.evictions;
        return;
    }
    if (!_geomResidency.resident) return;
    destroyGeometryBuffers(g, &_buffers);
    _geomResidency.resident = false;
    ++_geomResidency.evictions;
}

bool Pipeline::ensureGeometryResident(osg::GLExtensions* g)
{
    if (_geomResidency.chunked) {
        _geomResidency.resident = true;
        if (_geomResidency.residentChunkCount == 0) {
            // Preload chunks up to slot cap; rest load on demand in render.
            const uint32_t preload = std::min(_geomResidency.chunkCount, _geomResidency.slotCount);
            for (uint32_t c = 0; c < preload; ++c) ensureGeometryChunkResident(g, c);
        }
        return true;
    }
    if (_geomResidency.resident) return true;
    if (!_initialized) return false;
    // Re-upload geometry buffers from mmap'd model.
    _buffers.hasEdges = _model.hasEdges() && _model.edgeBytes() > 0;
    if (!uploadGeometryBuffers(g, _model, &_buffers)) return false;
    _geomResidency.resident = true;
    ++_geomResidency.loads;
    return true;
}

void Pipeline::setTexturePoolSlots(osg::GLExtensions* g, uint32_t slots)
{
    auto& tx = _buffers;
    if (!g || tx.textureCount == 0) return;
    const size_t oldBytes = tx.textureBytes;
    for (uint32_t p = 0; p < 2; ++p)
    {
        auto& pool = tx.texturePools[p];
        if (pool.array == 0) continue;
        const uint32_t n = std::max<uint32_t>(
            1, std::min<uint32_t>(slots, static_cast<uint32_t>(pool.entryCount)));
        if (n == pool.layers) continue;
        // Recreate the array with fewer layers. Contents are reloaded on
        // demand by ensureTexturesResident (the FVM pixels stay mapped).
        ::glDeleteTextures(1, &pool.array);
        ::glGenTextures(1, &pool.array);
        ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
        if (pool.format != 0)
        {
            const size_t blockBytes = pool.format == 2 ? 8 : 16;
            const size_t layerBytes = ((tx.textureMaxW + 3) / 4) * ((tx.textureMaxH + 3) / 4) * blockBytes;
            g->glCompressedTexImage3D(
                GL_TEXTURE_2D_ARRAY, 0,
                pool.format == 2
                    ? 0x8C4D /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT */
                    : 0x8E8D /* GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM */,
                static_cast<GLsizei>(tx.textureMaxW), static_cast<GLsizei>(tx.textureMaxH),
                static_cast<GLsizei>(n), 0, static_cast<GLsizei>(layerBytes * n), nullptr);
        }
        else
        {
            g->glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_SRGB8_ALPHA8,
                            static_cast<GLsizei>(tx.textureMaxW),
                            static_cast<GLsizei>(tx.textureMaxH),
                            static_cast<GLsizei>(n), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
        ::glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

        pool.layers = n;
        pool.slotOfEntry.assign(tx.textureCount, -1);
        pool.entryOfSlot.assign(n, -1);
        pool.lastUse.assign(tx.textureCount, 0);
        std::vector<uint32_t> page(tx.textureCount, 0xFFFFFFFFu);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(page.size() * sizeof(uint32_t)), page.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    tx.textureTick = 0;

    // Recompute the pool footprint from the new layer counts.
    size_t newBytes = 0;
    for (const auto& pool : tx.texturePools)
    {
        if (pool.array == 0) continue;
        if (pool.format != 0)
        {
            const size_t blockBytes = pool.format == 2 ? 8 : 16;
            newBytes += ((tx.textureMaxW + 3) / 4) * ((tx.textureMaxH + 3) / 4) * blockBytes * pool.layers;
        }
        else
        {
            newBytes += static_cast<size_t>(tx.textureMaxW) * tx.textureMaxH * 4 * pool.layers;
        }
    }
    tx.textureBytes = newBytes;
    if (newBytes >= oldBytes)
        tx.glBufferBytes += newBytes - oldBytes;
    else
        tx.glBufferBytes -= oldBytes - newBytes;
}

void Pipeline::ensureTexturesResident(osg::GLExtensions* g)
{
    auto& tx = _buffers;
    if (!g || tx.textureCount == 0 || !_model.textureData()) return;
    const fvm::MaterialRecord* mats = _model.materialData();
    const size_t matCount = _model.materialCount();
    if (!mats || matCount == 0) return;
    // A texture lives in the pool matching its storage family.
    auto poolForTexture = [&](uint32_t tid) -> uint32_t {
        if (tid >= tx.textureCount) return 0;
        return UploadedBuffers::texturePoolForFormat(_model.textureData()[tid].format);
    };

    // Entries referenced by a material. The tile-priority pass in render()
    // touches them in importance order; when it did not run (e.g. no tiles)
    // fall back to material-table order.
    bool anyTouched = false;
    for (uint32_t p = 0; p < 2 && !anyTouched; ++p)
    {
        const auto& pool = tx.texturePools[p];
        for (uint32_t tid = 1; tid < static_cast<uint32_t>(tx.textureCount); ++tid)
            if (tid < pool.lastUse.size() && pool.lastUse[tid] != 0) { anyTouched = true; break; }
    }
    if (!anyTouched)
    {
        for (size_t mi = 1; mi < matCount; ++mi)
        {
            const uint32_t tid = mats[mi].textureId;
            if (tid == 0 || tid >= tx.textureCount) continue;
            auto& pool = tx.texturePools[poolForTexture(tid)];
            if (tid < pool.lastUse.size()) pool.lastUse[tid] = ++tx.textureTick;
        }
    }

    for (uint32_t p = 0; p < 2; ++p)
    {
        auto& pool = tx.texturePools[p];
        if (pool.array == 0) continue;
        // Load the most important missing entries first (highest lastUse).
        std::vector<uint32_t> missing;
        for (uint32_t tid = 1; tid < static_cast<uint32_t>(tx.textureCount); ++tid)
        {
            if (poolForTexture(tid) != p) continue;
            if (tid >= pool.lastUse.size() || pool.lastUse[tid] == 0) continue;
            if (pool.slotOfEntry[tid] < 0) missing.push_back(tid);
        }
        if (missing.empty()) continue;
        std::sort(missing.begin(), missing.end(), [&](uint32_t a, uint32_t b){
            if (pool.lastUse[a] != pool.lastUse[b])
                return pool.lastUse[a] > pool.lastUse[b];
            return a < b;
        });

        bool uploaded = false;
        for (uint32_t tid : missing)
        {
            int slot = -1;
            uint32_t evicted = UINT32_MAX;
            for (size_t s = 0; s < pool.layers; ++s)
                if (pool.entryOfSlot[s] < 0) { slot = static_cast<int>(s); break; }
            if (slot < 0)
            {
                // LRU victim among this pool's resident entries.
                uint32_t victim = UINT32_MAX;
                uint64_t best = UINT64_MAX;
                for (size_t s = 0; s < pool.layers; ++s)
                {
                    const int32_t e = pool.entryOfSlot[s];
                    if (e < 0) continue;
                    if (pool.lastUse[e] < best) { best = pool.lastUse[e]; victim = static_cast<uint32_t>(e); }
                }
                if (victim == UINT32_MAX) break;
                slot = pool.slotOfEntry[victim];
                evicted = victim;
            }
            if (!uploadTextureLayer(g, _model, pool.array, tid,
                                    static_cast<uint32_t>(slot), pool.format))
            {
                // Roll back the tentative eviction: mappings stay committed
                // only after a successful upload, otherwise the victim's
                // page-table entry would keep pointing at a layer that is
                // about to be (or partially was) overwritten.
                continue;
            }
            if (evicted != UINT32_MAX)
            {
                pool.slotOfEntry[evicted] = -1;
                // Invalidate the victim in the page table NOW: until this
                // write lands the shader maps the victim to this slot and
                // samples the new texture under the victim's id.
                const uint32_t invalid = 0xFFFFFFFFu;
                g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
                g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                   static_cast<GLintptr>(evicted * sizeof(uint32_t)),
                                   sizeof(uint32_t), &invalid);
                g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
            pool.slotOfEntry[tid] = slot;
            pool.entryOfSlot[slot] = static_cast<int32_t>(tid);
            const uint32_t layer = static_cast<uint32_t>(slot);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               static_cast<GLintptr>(tid * sizeof(uint32_t)),
                               sizeof(uint32_t), &layer);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            uploaded = true;
        }
        if (uploaded)
        {
            ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
            g->glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
            ::glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        }
    }
}

void Pipeline::setTileLoadPriority(const std::vector<float>* priorities)
{
    if (priorities && !priorities->empty())
        _tileLoadPriority = *priorities;
    else
        _tileLoadPriority.clear();
}

bool Pipeline::tileInstanceChunksResident(uint32_t tile) const
{
    if (_instResidency.chunkCount == 0 || _instResidency.chunkSize == 0 ||
        !_tileSrc || tile >= _tileSrcCount)
        return true;
    const auto& tr = _tileSrc[tile];
    if (tr.instanceCount == 0) return true;
    const uint32_t first = tr.instanceOffset / _instResidency.chunkSize;
    const uint32_t last = (tr.instanceOffset + tr.instanceCount - 1) / _instResidency.chunkSize;
    for (uint32_t c = first; c <= last && c < _instResidency.chunkCount; ++c)
        if (_instResidency.slotOfChunk[c] < 0) return false;
    return true;
}

uint32_t Pipeline::ensureChunksForActivation(osg::GLExtensions* g, const fvm::Model& model, const std::vector<uint8_t>& activation)
{
    if (!_instSrc || _instResidency.chunkCount == 0) return 0;
    ++_instResidency.tick;
    _instResidency.loadsThisFrame = 0;
    uint32_t loaded = 0;
    const auto* tiles = model.tileData();
    const size_t tileCount = model.tileCount();
    if (tiles && tileCount > 0) {
        for (size_t t = 0; t < activation.size() && t < tileCount; ++t) {
            if (!activation[t]) continue;
            loaded += ensureInstanceChunksResident(g, tiles[t].instanceOffset, tiles[t].instanceOffset + tiles[t].instanceCount);
        }
    } else {
        loaded += ensureInstanceChunksResident(g, 0, _instSrcCount);
    }
    // A newly resident chunk adds geometry the cached pyramid never saw.
    if (loaded > 0) _hizDirty = true;
    // upload page table once if needed
    return loaded;
}

// Issues the staged PBO -> instance SSBO copy of the deferred job once its
// PBO fence is ready. Sets *changed when the page table must be rewritten.
void Pipeline::flushDeferredUpload(osg::GLExtensions* g, bool* changed)
{
    if (!_deferredUpload.active) return;
    const int ps = _deferredUpload.pboSlot;
    if (ps < 0 || _uploadFence[ps] != nullptr) return; // PBO still in flight
    using CopyBufProc = void(APIENTRY*)(unsigned int, unsigned int, long long, long long, long long);
    static auto copyBuf = reinterpret_cast<CopyBufProc>(wglGetProcAddress("glCopyBufferSubData"));
    g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[ps]);
    g->glBindBuffer(0x8F37u /*GL_COPY_WRITE_BUFFER*/, _buffers.instanceSsbo);
    if (copyBuf)
        copyBuf(0x8F36u, 0x8F37u, 0, (long long)_deferredUpload.dstBytes,
                (long long)_deferredUpload.srcBytes);
    g->glBindBuffer(0x8F36u, 0);
    g->glBindBuffer(0x8F37u, 0);
    // The staged copy landed pristine source data; re-apply visibility
    // overrides recorded while this chunk was away.
    if (_deferredUpload.chunk < _instResidency.slotOfChunk.size())
        applyVisibleOverrides(g, _deferredUpload.chunk,
                              _instResidency.slotOfChunk[_deferredUpload.chunk]);
    // Chunk content changed on the GPU; mark the static-camera pyramid dirty.
    _hizDirty = true;
    // Fence exactly this PBO slot: the next staging into it waits for the copy.
    using FenceProc = void*(APIENTRY*)(unsigned int, unsigned int);
    static auto fenceSync = reinterpret_cast<FenceProc>(wglGetProcAddress("glFenceSync"));
    if (fenceSync && _uploadFence[ps] == nullptr)
        _uploadFence[ps] = fenceSync(0x9117u /*GL_SYNC_GPU_COMMANDS_COMPLETE*/, 0);
    ++_instResidency.loads;
    ++_instResidency.loadsThisFrame;
    ++_instResidency.uploads;
    _instResidency.uploadBytes += _deferredUpload.srcBytes;
    _deferredUpload = DeferredUpload{};
    if (changed) *changed = true;
}

uint32_t Pipeline::ensureInstanceChunksResident(osg::GLExtensions* g, uint32_t begin, uint32_t end)
{
    if (!_instSrc || _instResidency.chunkCount == 0 || !g) return 0;
    using GLsyncPtr = void*;
    using WaitSyncProc = unsigned int(APIENTRY*)(GLsyncPtr, unsigned int, unsigned long long);
    using DeleteSyncProc = void(APIENTRY*)(GLsyncPtr);
    using FenceProc = void*(APIENTRY*)(unsigned int, unsigned int);
    static auto waitSync = reinterpret_cast<WaitSyncProc>(wglGetProcAddress("glClientWaitSync"));
    static auto deleteSync = reinterpret_cast<DeleteSyncProc>(wglGetProcAddress("glDeleteSync"));
    static auto fenceSync = reinterpret_cast<FenceProc>(wglGetProcAddress("glFenceSync"));
    // Non-blocking poll of in-flight upload fences (double-buffered PBO slots).
    for (int i = 0; i < 2; ++i) {
        if (!_uploadFence[i] || !waitSync || !deleteSync) continue;
        const unsigned int r = waitSync((GLsyncPtr)_uploadFence[i], 0x00000001u /*GL_SYNC_FLUSH_COMMANDS_BIT*/, 0ull);
        if (r == 0x911Au /*ALREADY_SIGNALED*/ || r == 0x911Cu /*CONDITION_SATISFIED*/) {
            deleteSync((GLsyncPtr)_uploadFence[i]);
            _uploadFence[i] = nullptr;
            ++_instResidency.fenceCompleted;
        }
    }

    if (end > _instSrcCount) end = _instSrcCount;
    if (begin >= end) return 0;
    const uint32_t cs = _instResidency.chunkSize;
    const uint32_t first = begin / cs;
    const uint32_t last = (end - 1) / cs;
    uint32_t loaded = 0;
    if (_instResidency.tick == 0) ++_instResidency.tick;
    bool changed = false;
    _instResidency.pendingChunks = 0;
    _instResidency.pendingBytes = 0;
    _instResidency.frameUploadMs = 0.0;
    // Deferred mode: finish the copy staged by a previous call first.
    flushDeferredUpload(g, &changed);

    // Explicit prioritized queue: missing chunks in [first,last], priority = distance from range front (stable).
    _instUploadQueue.clear();
    for (uint32_t c = first; c <= last && c < _instResidency.chunkCount; ++c) {
        _instResidency.lastUse[c] = _instResidency.tick;
        if (_instResidency.slotOfChunk[c] >= 0) continue;
        _instUploadQueue.push_back(c);
    }
    _instResidency.queuedChunks = (uint32_t)_instUploadQueue.size();

    const auto t0 = std::chrono::high_resolution_clock::now();
    for (size_t qi = 0; qi < _instUploadQueue.size(); ++qi) {
        // Deferred mode keeps at most one staged job; it is copied by the
        // next call (flushDeferredUpload above).
        if (_deferUpload && _deferredUpload.active) break;
        const uint32_t c = _instUploadQueue[qi];
        if (_instResidency.slotOfChunk[c] >= 0) continue;
        if (_instResidency.maxLoadsPerFrame > 0 && _instResidency.loadsThisFrame >= _instResidency.maxLoadsPerFrame) {
            _instResidency.pendingChunks++;
            // estimate remaining bytes
            for (size_t rqi = qi; rqi < _instUploadQueue.size(); ++rqi) {
                const uint32_t rc = _instUploadQueue[rqi];
                if (_instResidency.slotOfChunk[rc] >= 0) continue;
                const size_t cnt = std::min<size_t>(cs, (size_t)_instSrcCount - (size_t)rc * cs);
                _instResidency.pendingBytes += cnt * sizeof(InstanceRecord);
            }
            break;
        }
        int slot = -1;
        for (uint32_t s = 0; s < _instResidency.slotCount; ++s) { if (_instResidency.chunkOfSlot[s] < 0) { slot = (int)s; break; } }
        if (slot < 0) {
            uint32_t victim = UINT32_MAX; uint64_t best = UINT64_MAX;
            for (uint32_t cc = 0; cc < _instResidency.chunkCount; ++cc) {
                if (_instResidency.slotOfChunk[cc] < 0) continue;
                if (_instResidency.lastUse[cc] == _instResidency.tick) continue; // pinned this frame
                if (_instResidency.lastUse[cc] < best) { best = _instResidency.lastUse[cc]; victim = cc; }
            }
            if (victim == UINT32_MAX) {
                _instResidency.pendingChunks++;
                const size_t cnt = std::min<size_t>(cs, (size_t)_instSrcCount - (size_t)c * cs);
                _instResidency.pendingBytes += cnt * sizeof(InstanceRecord);
                continue;
            }
            slot = _instResidency.slotOfChunk[victim];
            _instResidency.slotOfChunk[victim] = -1;
            _instResidency.chunkOfSlot[slot] = -1;
            ++_instResidency.evictions;
        }
        const size_t srcOffsetInstances = (size_t)c * cs;
        const size_t count = std::min<size_t>(cs, (size_t)_instSrcCount - srcOffsetInstances);
        const size_t dstBytesOffset = (size_t)slot * cs * sizeof(InstanceRecord);
        const size_t srcBytes = count * sizeof(InstanceRecord);

        const void* uploadSrc = static_cast<const void*>(_instSrc + srcOffsetInstances);

        // Deferred cross-frame copy (opt-in): stage into a free persistent PBO
        // now, record the job, and let the NEXT call issue the GL copy
        // (flushDeferredUpload) so it overlaps the work in between.
        if (_deferUpload)
        {
            const int pboSlot = _uploadPboSlot & 1;
            if (_uploadFence[pboSlot] != nullptr) break; // PBO still in flight
            _uploadPboSlot ^= 1;
            if (_uploadPbo[pboSlot] == 0) g->glGenBuffers(1, &_uploadPbo[pboSlot]);
            g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[pboSlot]);
            const bool canPersist =
                (_uploadPboPtr[pboSlot] != nullptr && _uploadPboBytes[pboSlot] >= srcBytes);
            if (canPersist)
            {
                std::memcpy(_uploadPboPtr[pboSlot], uploadSrc, srcBytes);
            }
            else
            {
                if (_uploadPboPtr[pboSlot]) { g->glUnmapBuffer(0x8F36u); _uploadPboPtr[pboSlot] = nullptr; _uploadPboBytes[pboSlot] = 0; }
                using BufferStorageProc = void(APIENTRY*)(unsigned int, long long, const void*, unsigned int);
                using MapRangeProc = void*(APIENTRY*)(unsigned int, long long, long long, unsigned int);
                static auto bufferStorage = reinterpret_cast<BufferStorageProc>(wglGetProcAddress("glBufferStorage"));
                static auto mapRange = reinterpret_cast<MapRangeProc>(wglGetProcAddress("glMapBufferRange"));
                bool mapped = false;
                if (bufferStorage && mapRange)
                {
                    g->glDeleteBuffers(1, &_uploadPbo[pboSlot]);
                    g->glGenBuffers(1, &_uploadPbo[pboSlot]);
                    g->glBindBuffer(0x8F36u, _uploadPbo[pboSlot]);
                    const unsigned int storageFlags = 0x0042u;
                    const unsigned int mapFlags = 0x00C2u;
                    bufferStorage(0x8F36u, (long long)srcBytes, uploadSrc, storageFlags | mapFlags);
                    void* ptr = mapRange(0x8F36u, 0, (long long)srcBytes, mapFlags);
                    if (ptr) { _uploadPboPtr[pboSlot] = ptr; _uploadPboBytes[pboSlot] = srcBytes; mapped = true; }
                }
                if (!mapped)
                    g->glBufferData(0x8F36u, srcBytes, uploadSrc, GL_STREAM_DRAW);
            }
            g->glBindBuffer(0x8F36u, 0);
            _instResidency.slotOfChunk[c] = slot;
            _instResidency.chunkOfSlot[slot] = static_cast<int32_t>(c);
            _deferredUpload = DeferredUpload{};
            _deferredUpload.active = true;
            _deferredUpload.chunk = c;
            _deferredUpload.pboSlot = pboSlot;
            _deferredUpload.dstBytes = static_cast<uint32_t>(dstBytesOffset);
            _deferredUpload.srcBytes = static_cast<uint32_t>(srcBytes);
            break;
        }

        // Double-PBO staging (persistent-mapped when available).
        const int pboSlot = _uploadPboSlot & 1;
        _uploadPboSlot ^= 1;
        if (_uploadPbo[pboSlot] == 0) g->glGenBuffers(1, &_uploadPbo[pboSlot]);
        g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[pboSlot]);
        const bool canPersist = (_uploadPboPtr[pboSlot] != nullptr && _uploadPboBytes[pboSlot] >= srcBytes);
        if (canPersist) {
            std::memcpy(_uploadPboPtr[pboSlot], uploadSrc, srcBytes);
        } else {
            // (Re)allocate; try persistent map once per slot.
            if (_uploadPboPtr[pboSlot]) { g->glUnmapBuffer(0x8F36u); _uploadPboPtr[pboSlot] = nullptr; _uploadPboBytes[pboSlot] = 0; }
            // Try immutable persistent-mapped storage.
            using BufferStorageProc = void(APIENTRY*)(unsigned int, long long, const void*, unsigned int);
            using MapRangeProc = void*(APIENTRY*)(unsigned int, long long, long long, unsigned int);
            static auto bufferStorage = reinterpret_cast<BufferStorageProc>(wglGetProcAddress("glBufferStorage"));
            static auto mapRange = reinterpret_cast<MapRangeProc>(wglGetProcAddress("glMapBufferRange"));
            bool mapped = false;
            if (bufferStorage && mapRange) {
                // Need a fresh buffer name for BufferStorage (immutable). Delete old.
                g->glDeleteBuffers(1, &_uploadPbo[pboSlot]);
                g->glGenBuffers(1, &_uploadPbo[pboSlot]);
                g->glBindBuffer(0x8F36u, _uploadPbo[pboSlot]);
                const unsigned int storageFlags = 0x0042u; /*MAP_WRITE_BIT|MAP_PERSISTENT_BIT*/
                const unsigned int mapFlags = 0x00C2u; /*MAP_WRITE_BIT|MAP_PERSISTENT_BIT|MAP_COHERENT_BIT*/
                bufferStorage(0x8F36u, (long long)srcBytes, uploadSrc, storageFlags | mapFlags);
                void* ptr = mapRange(0x8F36u, 0, (long long)srcBytes, mapFlags);
                if (ptr) { _uploadPboPtr[pboSlot] = ptr; _uploadPboBytes[pboSlot] = srcBytes; mapped = true; }
            }
            if (!mapped) {
                g->glBufferData(0x8F36u, srcBytes, uploadSrc, GL_STREAM_DRAW);
            }
        }
        g->glBindBuffer(0x8F37u /*GL_COPY_WRITE_BUFFER*/, _buffers.instanceSsbo);
        using CopyBufProc = void(APIENTRY*)(unsigned int, unsigned int, long long, long long, long long);
        static auto copyBuf = reinterpret_cast<CopyBufProc>(wglGetProcAddress("glCopyBufferSubData"));
        if (copyBuf) copyBuf(0x8F36u, 0x8F37u, 0, (long long)dstBytesOffset, (long long)srcBytes);
        else g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)dstBytesOffset, (GLsizeiptr)srcBytes, uploadSrc);
        g->glBindBuffer(0x8F36u, 0);
        g->glBindBuffer(0x8F37u, 0);

        _instResidency.slotOfChunk[c] = slot;
        _instResidency.chunkOfSlot[slot] = (int32_t)c;
        applyVisibleOverrides(g, c, slot);
        ++_instResidency.loads;
        ++_instResidency.loadsThisFrame;
        ++_instResidency.uploads;
        _instResidency.uploadBytes += srcBytes;
        ++loaded;
        changed = true;
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    _instResidency.frameUploadMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    _instResidency.lastUploadMs = _instResidency.frameUploadMs;

    if (changed) {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pageTableSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, _instResidency.slotOfChunk.size()*sizeof(int32_t), _instResidency.slotOfChunk.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        // Fence for async DMA completion tracking (non-blocking poll next call).
        const int fenceSlot = _uploadPboSlot & 1;
        if (!_uploadFence[fenceSlot] && fenceSync) _uploadFence[fenceSlot] = fenceSync(0x9117u /*GL_SYNC_GPU_COMMANDS_COMPLETE*/, 0);
        if (!_uploadFence[1 - fenceSlot] && fenceSync) _uploadFence[1 - fenceSlot] = fenceSync(0x9117u, 0);
    }
    return loaded;
}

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
    _tilePriority.assign(bucketCount, 0.0f);
    _sortKeyA.assign(bucketCount, 0.0f);
    _sortKeyB.assign(bucketCount, 0.0f);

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
            for (size_t t = 0; t < tiles; ++t)
            {
                // V: AABB vs frustum, p-vertex (furthest corner along the
                // plane normal); if it is outside any plane the box is out.
                bool visible = true;
                if (_hasFrustum)
                {
                    for (int p = 0; p < 6 && visible; ++p)
                    {
                        const float* pl = &_frustum[p * 4];
                        const float x = _tileCenter[t * 3 + 0] +
                                        (pl[0] >= 0.0f ? _tileHalf[t * 3 + 0] : -_tileHalf[t * 3 + 0]);
                        const float y = _tileCenter[t * 3 + 1] +
                                        (pl[1] >= 0.0f ? _tileHalf[t * 3 + 1] : -_tileHalf[t * 3 + 1]);
                        const float z = _tileCenter[t * 3 + 2] +
                                        (pl[2] >= 0.0f ? _tileHalf[t * 3 + 2] : -_tileHalf[t * 3 + 2]);
                        if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < 0.0f)
                            visible = false;
                    }
                }
                if (!visible)
                {
                    _tilePriority[t] = 0.0f;
                    continue;
                }

                // A: projected AABB area in pixels (approx). Clamp behind corners to
                // a small positive w to reduce the "all-behind => huge" artifacts
                // when the camera is very near a tile face (P/A refinement, step 1).
                float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                int behind = 0;
                for (int corner = 0; corner < 8; ++corner)
                {
                    const float x = _tileCenter[t * 3 + 0] +
                                    ((corner & 1) ? _tileHalf[t * 3 + 0] : -_tileHalf[t * 3 + 0]);
                    const float y = _tileCenter[t * 3 + 1] +
                                    ((corner & 2) ? _tileHalf[t * 3 + 1] : -_tileHalf[t * 3 + 1]);
                    const float z = _tileCenter[t * 3 + 2] +
                                    ((corner & 4) ? _tileHalf[t * 3 + 2] : -_tileHalf[t * 3 + 2]);
                    const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
                    const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
                    float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                    if (cw <= 1e-5f)
                    {
                        ++behind;
                        // Use a small epsilon to keep a finite projection for
                        // partially-behind tiles instead of forcing a huge priority.
                        cw = 1e-5f;
                    }
                    float px = (cx / cw) * halfW;
                    float py = (cy / cw) * halfH;
                    // Clamp to a slightly expanded viewport to approximate visible
                    // screen contribution without letting far-off projections explode.
                    const float padX = halfW * 1.2f;
                    const float padY = halfH * 1.2f;
                    px = std::max(-padX, std::min(padX, px));
                    py = std::max(-padY, std::min(padY, py));
                    minX = std::min(minX, px);
                    maxX = std::max(maxX, px);
                    minY = std::min(minY, py);
                    maxY = std::max(maxY, py);
                }
                if (behind == 8)
                    _tilePriority[t] = 0.0f;
                else
                    _tilePriority[t] = std::max((maxX - minX) * (maxY - minY), 1e-3f);
            }
        }

        // Precompute the sort keys once: O(T) heavy math, then every one of
        // the O(T log T) comparisons is two array reads. Ordering matches the
        // old per-comparison version: projected area desc, then angular size
        // (halfDiag^2 / distance^2) desc, then nearest, then tile id.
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
        }
        std::sort(_tileOrder.begin(), _tileOrder.end(), [this](uint32_t a, uint32_t b) {
            const float pa = _sortKeyA[a];
            const float pb = _sortKeyA[b];
            if (pa != pb) return pa > pb;
            const float sa = _sortKeyB[a];
            const float sb = _sortKeyB[b];
            if (sa != sb) return sa > sb;
            return a < b;
        });
        _orderValid = true;
        _lastResortFrame = _frameIndex;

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
    const int passes = _hasOcclusionMask ? 2 : 1;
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
            if (pass == 0 ? maskedOut : !maskedOut) continue;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f)
                break;
            // Working-set cap: once the cap is reached, only on-screen tiles may
            // still consume budget. Off-screen tiles would be evicted again in
            // the same update, so loading them would be pure churn.
            if (_maxActive > 0 && _activeInstances >= _maxActive &&
                (!_hasViewProj || _tilePriority[tile] <= 0.0f))
                continue;
            const uint32_t inst = _tileInstanceCount[tile];
            uint32_t cost = (_costWeightedBudget && tile < _tileCost.size() && _tileCost[tile] > 0)
                ? _tileCost[tile] : inst;
            // IO term: the tile's instance chunks are not resident, so this
            // activation will compete for the shared upload budget. Charge a
            // 50% penalty so resident tiles win ties under a capped pool.
            if (_hasTileIoPending && tile < _tileIoPending.size() && _tileIoPending[tile])
                cost += std::max(cost / 2u, 1u);
            // Sustained active-set cap: never let the working set exceed the
            // GPU budget that keeps the target frame rate. The priority walk
            // stops here (later tiles are less important), so the scene stays
            // progressive instead of over-activating and dropping below 60fps.
            if (_activeCostCap > 0 && _activeCost + cost > _activeCostCap)
            {
                capReached = true;
                break;
            }
            _tileActivation[tile] = 1;
            if (tile < _tileActivatedCost.size()) _tileActivatedCost[tile] = cost;
            activated += inst;
            activatedCost += cost;
            _activeCost += cost;
            _activeInstances += inst;
            ++_activeTiles;
            if (tile < _tileResidency.size()) { if (_tileResidency[tile] == 1 && _prefetchedTiles > 0) --_prefetchedTiles; _tileResidency[tile] = 2; ++_residentTiles; }
        }
        if (capReached || activatedCost >= _budget) break;
    }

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

    // Telemetry for the deferred backlog: inactive tiles currently carrying
    // mask==0. Cheap O(T) walk; zero when no hint is set. Near a wall with
    // the camera idle this is the count of tiles behind the wall that the
    // second pass has not streamed in yet.
    _occludedDeferred = 0;
    if (_hasOcclusionMask)
    {
        const size_t tiles = _tileOcclusionMask.size();
        for (size_t t = 0; t < tiles; ++t)
            if (!_tileActivation[t] && _tileOcclusionMask[t] == 0)
                ++_occludedDeferred;
    }
    // 2-phase HZB candidates: same deferred set (stale-HZB rejects) that will be
    // rescued automatically when the refreshed mask marks them visible.
    _occlusionCandidates = _occludedDeferred;

    // IO-pending backlog: inactive tiles whose instance chunks are not
    // resident (activation would upload). Telemetry for the IO cost term.
    _ioPendingTiles = 0;
    if (_hasTileIoPending)
    {
        const size_t tiles = std::min(_tileIoPending.size(), _tileActivation.size());
        for (size_t t = 0; t < tiles; ++t)
            if (!_tileActivation[t] && _tileIoPending[t]) ++_ioPendingTiles;
    }

    // Reclaim: bound the working set by deactivating tiles that are off
    // screen and have been for a while. Visible tiles never leave, so the
    // image cannot change; when the camera returns, they stream back in
    // through the normal priority walk. This is what keeps a long orbit over
    // a 10M model from activating every tile it flies past.
    _evictedLastUpdate = 0;
    const bool overCostCap = (_activeCostCap > 0 && _activeCost > _activeCostCap);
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
              (_activeCostCap > 0 && _activeCost > _activeCostCap)) &&
             _evictedLastUpdate < maxEvictionsPerUpdate;
             ++t)
        {
            if (!_tileActivation[t]) continue;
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
        // Hard cap: if evicting every off-screen tile was not enough, drop the
        // lowest-priority on-screen tiles too (controlled pop, tail of the
        // priority order first). Each eviction arms a reactivation cooldown so
        // the strict cap cannot degenerate into per-frame evict/activate churn.
        if (_hardMaxActive && _maxActive > 0 &&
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
        for (size_t t = 0; t < _tileResidency.size(); ++t) {
            if (_tileActivation[t]) { _tileResidency[t] = 2; ++_residentTiles; }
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

void Pipeline::updateGeometryGpuRecord(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRecordsCpu.size()) return;
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       static_cast<GLintptr>(geomIndex * sizeof(GeometryRecord)),
                       sizeof(GeometryRecord), &_geomRecordsCpu[geomIndex]);
    const DrawElementsIndirectCommand& cmd = _geomCommandsCpu[geomIndex];
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[s]);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           static_cast<GLintptr>(geomIndex * sizeof(DrawElementsIndirectCommand)),
                           sizeof(DrawElementsIndirectCommand), &cmd);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pickCommandSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       static_cast<GLintptr>(geomIndex * sizeof(DrawElementsIndirectCommand)),
                       sizeof(DrawElementsIndirectCommand), &cmd);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void Pipeline::uploadGeometryData(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return;
    const fvm::GeometryView geom = _model.geometry(geomIndex);
    GeomResidency& r = _geomRes[geomIndex];
    const size_t posOff = static_cast<size_t>(geom.positions - _model.positionsBase()) * sizeof(int16_t);
    const size_t posBytes = geom.positionCount * 3 * sizeof(int16_t);
    const size_t normOff = static_cast<size_t>(geom.normals - _model.normalsBase()) * sizeof(int8_t);
    const size_t normBytes = geom.normalCount * 2 * sizeof(int8_t);
    const size_t idxOff = static_cast<size_t>(geom.indices - _model.indicesBase()) * sizeof(uint32_t);
    const size_t idxBytes = geom.indexCount * sizeof(uint32_t);

    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)posOff, (GLsizeiptr)posBytes, geom.positions);
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)normOff, (GLsizeiptr)normBytes, geom.normals);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)idxOff, (GLsizeiptr)idxBytes, geom.indices);

    r.posBytes = posBytes; r.normBytes = normBytes; r.idxBytes = idxBytes;
    r.baseVertex = static_cast<uint32_t>(geom.positions - _model.positionsBase()) / 3;
    r.firstIndex = static_cast<uint32_t>(geom.indices - _model.indicesBase());
    r.totalBytes = posBytes + normBytes + idxBytes;
    g->glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}

void Pipeline::evictGeometry(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return;
    GeomResidency& r = _geomRes[geomIndex];
    if (!r.resident) return;
    r.resident = false;
    _geomResidentBytes = (_geomResidentBytes > r.totalBytes) ? (_geomResidentBytes - r.totalBytes) : 0;
    ++_residency.evictedGeometries;

    DrawElementsIndirectCommand zeroCmd{};
    zeroCmd.baseInstance = static_cast<uint32_t>(geomIndex);
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[s]);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           (GLintptr)(geomIndex * sizeof(DrawElementsIndirectCommand)),
                           sizeof(DrawElementsIndirectCommand), &zeroCmd);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pickCommandSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       (GLintptr)(geomIndex * sizeof(DrawElementsIndirectCommand)),
                       sizeof(DrawElementsIndirectCommand), &zeroCmd);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

bool Pipeline::ensureGeometryResident(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return false;
    GeomResidency& r = _geomRes[geomIndex];
    r.lastUse = _residencyFrame;
    if (r.resident) return true;

    const fvm::GeometryView geom = _model.geometry(geomIndex);
    const size_t total = geom.positionCount * 3 * sizeof(int16_t)
                       + geom.normalCount * 2 * sizeof(int8_t)
                       + geom.indexCount * sizeof(uint32_t);
    if (_geomResidencyBudgetBytes > 0)
    {
        while (_geomResidentBytes + total > _geomResidencyBudgetBytes)
        {
            size_t victim = static_cast<size_t>(-1);
            uint64_t best = UINT64_MAX;
            for (size_t i = 0; i < _geomRes.size(); ++i)
            {
                if (!_geomRes[i].resident) continue;
                if (_geomNeeded.size() == _geomRes.size() && _geomNeeded[i]) continue;
                if (_geomRes[i].lastUse < best) { best = _geomRes[i].lastUse; victim = i; }
            }
            if (victim == static_cast<size_t>(-1) || victim == geomIndex) break;
            evictGeometry(g, victim);
        }
    }

    uploadGeometryData(g, geomIndex);
    r.resident = true;
    r.lastUse = _residencyFrame;
    _geomResidentBytes += r.totalBytes;
    ++_residency.geometryUploads;

    if (geomIndex < _geomCommandsCpu.size())
    {
        _geomCommandsCpu[geomIndex].count = static_cast<uint32_t>(geom.indexCount);
        _geomCommandsCpu[geomIndex].instanceCount = 0;
        _geomCommandsCpu[geomIndex].firstIndex = static_cast<uint32_t>(geom.indices - _model.indicesBase());
        _geomCommandsCpu[geomIndex].baseVertex = static_cast<uint32_t>(geom.positions - _model.positionsBase()) / 3;
        _geomCommandsCpu[geomIndex].baseInstance = static_cast<uint32_t>(geomIndex);
    }
    updateGeometryGpuRecord(g, geomIndex);
    return true;
}

void Pipeline::ensureResidency(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation)
{
    if (!_residencyInitialized) return;
    ++_residencyFrame;
    const size_t tileCount = _tileRes.size();
    const size_t geomCount = _geomRes.size();
    if (_geomNeeded.size() != geomCount) _geomNeeded.assign(geomCount, 0);
    std::fill(_geomNeeded.begin(), _geomNeeded.end(), 0);

    if (_model.tileCount() == 0)
    {
        for (size_t gi = 0; gi < geomCount; ++gi) ensureGeometryResident(g, gi);
        _residency.residentGeometries = 0;
        _residency.residentGeometryBytes = _geomResidentBytes;
        for (size_t i = 0; i < geomCount; ++i) if (_geomRes[i].resident) ++_residency.residentGeometries;
        return;
    }

    for (size_t t = 0; t < tileCount && t < tileActivation.size(); ++t)
    {
        const bool active = tileActivation[t] != 0;
        TileResidency& tr = _tileRes[t];
        if (active)
        {
            tr.lastUse = _residencyFrame;
            if (!tr.resident)
            {
                if (t < _model.tileCount())
                {
                    const fvm::TileRecord& rec = _model.tileData()[t];
                    const size_t ioff = rec.instanceOffset;
                    const size_t icnt = rec.instanceCount;
                    if (icnt > 0 && _model.instanceData())
                    {
                        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
                        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                           (GLintptr)(ioff * sizeof(fvm::Instance)),
                                           (GLsizeiptr)(icnt * sizeof(fvm::Instance)),
                                           _model.instanceData() + ioff);
                        if (_buffers.hasColors && _model.colorData())
                        {
                            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.colorSsbo);
                            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                               (GLintptr)(ioff * sizeof(uint32_t)),
                                               (GLsizeiptr)(icnt * sizeof(uint32_t)),
                                               _model.colorData() + ioff);
                        }
                        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
                    }
                }
                tr.resident = true;
                ++_residency.tileUploads;
                ++_residency.residentTiles;
            }
            if (t < _tileGeomRefs.size())
                for (uint32_t gid : _tileGeomRefs[t])
                    if (gid < geomCount) _geomNeeded[gid] = 1;
        }
        else if (tr.resident)
        {
            tr.resident = false;
            if (_residency.residentTiles > 0) --_residency.residentTiles;
            ++_residency.evictedTiles;
        }
    }

    for (size_t gi = 0; gi < geomCount; ++gi)
        if (_geomNeeded[gi]) ensureGeometryResident(g, gi);

    _residency.residentGeometries = 0;
    _residency.residentGeometryBytes = _geomResidentBytes;
    for (size_t i = 0; i < geomCount; ++i) if (_geomRes[i].resident) ++_residency.residentGeometries;

}

} // namespace gpu
