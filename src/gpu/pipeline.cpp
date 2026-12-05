// windows.h first: wglGetProcAddress (see copyBufferSubData below) needs
// it, and putting it before the GL headers gives glcorearb.h the canonical
// Windows APIENTRY. NOMINMAX is also set globally in CMakeLists.txt; the
// guard keeps this translation unit safe when compiled outside the project.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"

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
    unsigned int resetShader = 0, tileCullShader = 0, cullShader = 0,
                 vertShader = 0, fragShader = 0, pickShader = 0;

    if (!loadFile(resolveShaderPath("reset.comp.glsl"), &source))
    { if (error) *error = "reset shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &resetShader, error))
    { if (error) *error = "reset compile: " + *error; return false; }
    if (!linkComputeProgram(g, resetShader, &s.reset, error))
    { if (error && error->empty()) *error = "reset link failed"; return false; }

    if (!loadFile(resolveShaderPath("tile_cull.comp.glsl"), &source))
    { if (error) *error = "tile cull shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &tileCullShader, error))
    { if (error) *error = "tile cull compile: " + *error; return false; }
    if (!linkComputeProgram(g, tileCullShader, &s.tileCull, error))
    { if (error && error->empty()) *error = "tile cull link failed"; return false; }

    if (!loadFile(resolveShaderPath("cull.comp.glsl"), &source))
    { if (error) *error = "cull shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &cullShader, error))
    { if (error) *error = "cull compile: " + *error; return false; }
    if (!linkComputeProgram(g, cullShader, &s.cull, error))
    { if (error && error->empty()) *error = "cull link failed"; return false; }

    if (!loadFile(resolveShaderPath("instance.vert.glsl"), &source))
    { if (error) *error = "vert shader not found"; return false; }
    if (!compileShader(g, GL_VERTEX_SHADER, source.c_str(), &vertShader, error))
    { if (error) *error = "vert compile: " + *error; return false; }
    if (!loadFile(resolveShaderPath("instance.frag.glsl"), &source))
    { if (error) *error = "frag shader not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &fragShader, error))
    { if (error) *error = "frag compile: " + *error; return false; }
    if (!linkProgram(g, vertShader, fragShader, &s.draw, error))
    { if (error) *error = "draw link: " + *error; return false; }

    if (!loadFile(resolveShaderPath("pick.frag.glsl"), &source))
    { if (error) *error = "pick shader not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &pickShader, error))
    { if (error) *error = "pick compile: " + *error; return false; }
    if (!linkProgram(g, vertShader, pickShader, &s.pick, error))
    { if (error) *error = "pick link: " + *error; return false; }

    // --- Hi-Z programs ---------------------------------------------------
    unsigned int hizShader = 0;
    if (!loadFile(resolveShaderPath("hiz_init.comp.glsl"), &source))
    { if (error) *error = "hiz_init shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &hizShader, error))
    { if (error) *error = "hiz_init compile: " + *error; return false; }
    if (!linkComputeProgram(g, hizShader, &s.hizInit, error))
    { if (error && error->empty()) *error = "hiz_init link failed"; return false; }

    if (!loadFile(resolveShaderPath("hiz_reduce.comp.glsl"), &source))
    { if (error) *error = "hiz_reduce shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &hizShader, error))
    { if (error) *error = "hiz_reduce compile: " + *error; return false; }
    if (!linkComputeProgram(g, hizShader, &s.hizReduce, error))
    { if (error && error->empty()) *error = "hiz_reduce link failed"; return false; }

    if (!loadFile(resolveShaderPath("hiz_test.comp.glsl"), &source))
    { if (error) *error = "hiz_test shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &hizShader, error))
    { if (error) *error = "hiz_test compile: " + *error; return false; }
    if (!linkComputeProgram(g, hizShader, &s.hizTest, error))
    { if (error && error->empty()) *error = "hiz_test link failed"; return false; }

    // --- SSAO programs ---------------------------------------------------
    unsigned int ssaoShader = 0;
    if (!loadFile(resolveShaderPath("ssao.comp.glsl"), &source))
    { if (error) *error = "ssao shader not found"; return false; }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &ssaoShader, error))
    { if (error) *error = "ssao compile: " + *error; return false; }
    if (!linkComputeProgram(g, ssaoShader, &s.ssao, error))
    { if (error && error->empty()) *error = "ssao link failed"; return false; }

    unsigned int ssaoVert = 0, ssaoFrag = 0;
    if (!loadFile(resolveShaderPath("ssao_quad.vert.glsl"), &source))
    { if (error) *error = "ssao_quad vert not found"; return false; }
    if (!compileShader(g, GL_VERTEX_SHADER, source.c_str(), &ssaoVert, error))
    { if (error) *error = "ssao_quad vert compile: " + *error; return false; }
    if (!loadFile(resolveShaderPath("ssao_quad.frag.glsl"), &source))
    { if (error) *error = "ssao_quad frag not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &ssaoFrag, error))
    { if (error) *error = "ssao_quad frag compile: " + *error; return false; }
    if (!linkProgram(g, ssaoVert, ssaoFrag, &s.ssaoQuad, error))
    { if (error && error->empty()) *error = "ssao_quad link failed"; return false; }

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
    s.uSsaoInvViewProj = uniformLocation(g, s.ssao, "uInvViewProj");
    s.uSsaoSize = uniformLocation(g, s.ssao, "uSize");
    s.uSsaoCameraPos = uniformLocation(g, s.ssao, "uCameraPos");
    s.uSsaoRadius = uniformLocation(g, s.ssao, "uRadius");
    s.uSsaoIntensity = uniformLocation(g, s.ssao, "uIntensity");
    s.uSsaoPixelScale = uniformLocation(g, s.ssao, "uPixelScale");
    s.uSsaoAo = uniformLocation(g, s.ssaoQuad, "uAo");

    s.uViewProjCull = uniformLocation(g, s.cull, "uViewProj");
    s.uFrustum = uniformLocation(g, s.cull, "uFrustum");
    s.uDisableFrustum = uniformLocation(g, s.cull, "uDisableFrustum");
    s.uActiveTiles = uniformLocation(g, s.cull, "uActiveTileCount");
    // uTileActivation is now an SSBO (binding 8), not a uniform array.
    s.uFrustumTile = uniformLocation(g, s.tileCull, "uFrustum");
    s.uDisableFrustumTile = uniformLocation(g, s.tileCull, "uDisableFrustum");
    s.uHasTiles = uniformLocation(g, s.cull, "uHasTiles");
    s.uAllVisible = uniformLocation(g, s.cull, "uAllVisible");
    s.uGroupsPerTile = uniformLocation(g, s.cull, "uGroupsPerTile");
    s.uTileCount = uniformLocation(g, s.cull, "uTileCount");
    s.uTileSize = uniformLocation(g, s.cull, "uTileSize");
    s.uInstanceCount = uniformLocation(g, s.cull, "uInstanceCount");
    s.uViewProjDraw = uniformLocation(g, s.draw, "uViewProj");
    s.uViewProjPick = uniformLocation(g, s.pick, "uViewProj");
    s.uCameraPos = uniformLocation(g, s.draw, "uCameraPos");
    s.uHasColors = uniformLocation(g, s.draw, "uHasColors");
    s.uHasColorsPick = uniformLocation(g, s.pick, "uHasColors");
    s.uLodPx = uniformLocation(g, s.cull, "uLodPx");
    s.uPixelScale = uniformLocation(g, s.cull, "uPixelScale");
    s.uCameraPosCull = uniformLocation(g, s.cull, "uCameraPos");
    s.uProxyCmdIndex = uniformLocation(g, s.cull, "uProxyCmdIndex");
    s.uProxyDraw = uniformLocation(g, s.draw, "uProxyDraw");
    s.uProxyDrawPick = uniformLocation(g, s.pick, "uProxyDraw");
    s.uEdgeCmdBase = uniformLocation(g, s.cull, "uEdgeCmdBase");
    s.uEdgeMode = uniformLocation(g, s.draw, "uEdgeMode");
    s.uMono = uniformLocation(g, s.draw, "uMono");
    s.uLightDir = uniformLocation(g, s.draw, "uLightDir");
    s.uLightIntensity = uniformLocation(g, s.draw, "uLightIntensity");
    s.uIsolate = uniformLocation(g, s.cull, "uIsolate");
    s.uRoughness = uniformLocation(g, s.draw, "uRoughness");
    s.uMetalness = uniformLocation(g, s.draw, "uMetalness");
    s.ready = true;
    return true;
}

bool Pipeline::initialize(osg::GLExtensions* g, std::string* error)
{
    if (_initialized) return true;

    if (!upload(g, _model, &_buffers, error, /*deferGeometry=*/true))
    {
        if (error && error->empty()) *error = "GPU buffer upload failed";
        return false;
    }

    // Programs are model-independent: compile once per process, then reuse.
    // Doing this on every HUD model switch added ~27 ms of shader compilation
    // to the frame loop and made the window appear frozen.
    if (!compileSharedPrograms(g, error)) return false;
    {
        const SharedPrograms& s = sharedPrograms();
        _resetProgram = s.reset;
        _tileCullProgram = s.tileCull;
        _cullProgram = s.cull;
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
        _uGroupsPerTile = s.uGroupsPerTile;
        _uTileCount = s.uTileCount;
        _uTileSize = s.uTileSize;
        _uInstanceCount = s.uInstanceCount;
        _uViewProjDraw = s.uViewProjDraw;
        _uViewProjPick = s.uViewProjPick;
        _uCameraPos = s.uCameraPos;
        _uHasColors = s.uHasColors;
        _uRoughness = s.uRoughness;
        _uMetalness = s.uMetalness;
        _uHasColorsPick = s.uHasColorsPick;
        _uProxyDraw = s.uProxyDraw;
        _uProxyDrawPick = s.uProxyDrawPick;
        _uEdgeCmdBase = s.uEdgeCmdBase;
        _uEdgeMode = s.uEdgeMode;
        _uMono = s.uMono;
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

    // Deferred upload: disable geometry commands until data is resident.
    for (size_t gi = 0; gi < _buffers.geometryCount; ++gi)
    {
        DrawElementsIndirectCommand z{};
        z.baseInstance = static_cast<uint32_t>(gi);
        for (int slot = 0; slot < UploadedBuffers::kFrameRingSlots; ++slot)
        {
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[slot]);
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(gi * sizeof(DrawElementsIndirectCommand)),
                               sizeof(DrawElementsIndirectCommand), &z);
        }
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pickCommandSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           (GLintptr)(gi * sizeof(DrawElementsIndirectCommand)),
                           sizeof(DrawElementsIndirectCommand), &z);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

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
                    bool allowProxy)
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
        for (int i = 0; i < 8; ++i)
        {
            g->glActiveTexture(GL_TEXTURE0 + i);
            ::glBindTexture(GL_TEXTURE_2D, i < _hizLevels ? _hizTex[i] : _hizTex[0]);
            if (s.uHizSamplers >= 0) g->glUniform1i(s.uHizSamplers + i, i);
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

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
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
        const bool proxyActive = allowProxy && lodProxyActive();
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
                            (_edgesEnabled && _buffers.hasEdges)
                                ? static_cast<unsigned int>(_buffers.geometryCount)
                                : 0xFFFFFFFFu);
    }

    if (_uFrustum >= 0) g->glUniform4fv(_uFrustum, 6, frustum);
    if (_uDisableFrustum >= 0) g->glUniform1ui(_uDisableFrustum, _frustumCulling ? 0u : 1u);
    if (_uHasTiles >= 0) g->glUniform1ui(_uHasTiles, _buffers.tileCount > 0 ? 1u : 0u);
    if (_uAllVisible >= 0) g->glUniform1ui(_uAllVisible, allVisible ? 1u : 0u);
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

    if (_buffers.tileCount > 0)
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

void Pipeline::render(osg::GLExtensions* g, const float viewProj[16],
                      const float frustum[24], const float cameraPos[3],
                      const std::vector<uint8_t>& tileActivation,
                      int width, int height,
                      const PbrStyle& pbr)
{
    if (!_initialized) return;

    const int slot = _ringSlot;
    _lastCameraPos[0] = cameraPos[0];
    _lastCameraPos[1] = cameraPos[1];
    _lastCameraPos[2] = cameraPos[2];

    // On-demand GPU buffer residency (tile instance/color ranges + geometry LRU).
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
    g->glUseProgram(_drawProgram);
    if (_uViewProjDraw >= 0) g->glUniformMatrix4fv(_uViewProjDraw, 1, GL_FALSE, viewProj);
    if (_uCameraPos >= 0) g->glUniform3fv(_uCameraPos, 1, cameraPos);
    if (_uHasColors >= 0) g->glUniform1i(_uHasColors, _buffers.hasColors ? 1 : 0);
    if (_uRoughness >= 0) g->glUniform1f(_uRoughness, pbr.roughness);
    if (_uMetalness >= 0) g->glUniform1f(_uMetalness, pbr.metalness);
    // Monochrome review mode (roadmap P1): flat neutral albedo, lighting
    // kept, so shape reads without per-instance colors.
    if (_uMono >= 0) g->glUniform1i(_uMono, _displayMode == DisplayMode::Mono ? 1 : 0);
    if (_uLightDir >= 0) g->glUniform3fv(_uLightDir, 1, _lightDir);
    if (_uLightIntensity >= 0) g->glUniform1f(_uLightIntensity, _lightIntensity);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);
    // Proxy instance list (binding 10), read by the proxy vertex path only.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
    // Selection mask (binding 11), read by the fragment stage for the
    // multi-select highlight tint.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, _buffers.selectionSsbo);

    // Interaction LOD proxy (PARITY_ROADMAP 8.2 P0): same decision the cull
    // pass used, so the routing and the draw can never disagree.
    const bool proxyDrawn = lodProxyActive();

    g->glBindVertexArray(_buffers.vao);
    // Critical: indirect commands come from GL_DRAW_INDIRECT_BUFFER, not SSBO.
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
    // Approximate per-instance transparency: alpha blending with depth
    // writes kept on. Fully opaque scenes are unaffected (alpha = 1 makes
    // the blend an identity), transparent-on-top still blends, but a
    // transparent surface drawn BEFORE something behind it hides that
    // geometry - no sort, documented v1 limitation (roadmap 3.2a).
    // The proxy MDI below shares the same blend state.
    if (_buffers.hasColors && _alphaBlend)
    {
        ::glEnable(GL_BLEND);
        ::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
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
    if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
    if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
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
        g->glBindVertexArray(_buffers.edgeVao);
        g->glMultiDrawElementsIndirect(
            GL_LINES, GL_UNSIGNED_INT,
            reinterpret_cast<const void*>(
                _buffers.geometryCount * sizeof(DrawElementsIndirectCommand)),
            static_cast<GLsizei>(_buffers.geometryCount),
            static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        ::glDepthMask(GL_TRUE);
        ::glDisable(GL_POLYGON_OFFSET_LINE);
        g->glBindVertexArray(_buffers.vao);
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
        g->glBindVertexArray(_buffers.cubeVao);
        g->glMultiDrawElementsIndirect(
            GL_TRIANGLES, GL_UNSIGNED_INT,
            reinterpret_cast<const void*>(
                _buffers.proxyCommandIndex() * sizeof(DrawElementsIndirectCommand)),
            1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
        // VAO 0 (unbind) happens in the shared tail below.
    }
    if (_timerActive)
    {
        // The query covers BOTH indirect draws: the proxy pass is part of
        // the draw cost the budget controller targets.
        g->glEndQuery(GL_TIME_ELAPSED);
        _drawSlot = (_drawSlot + 1) % kTimerSlots;
    }
    if (_buffers.hasColors && _alphaBlend) ::glDisable(GL_BLEND);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    // SSAO after the scene: multiplies the finished frame by the AO factor
    // (depth-only, no scene color target). Included in the draw timing below
    // because it is part of the frame's rendering cost. Wireframe lines are
    // not shaded surfaces, so the effect is skipped there.
    if (_ssaoEnabled && !wireframe && width > 0 && height > 0)
        renderSsao(g, width, height, viewProj, cameraPos);

    const auto t3 = std::chrono::high_resolution_clock::now();
    _stats.drawCalls = 1 + (edgesDrawn ? 1 : 0) + (proxyDrawn ? 1 : 0);
    _stats.cullMs = std::chrono::duration<float, std::milli>(t2 - t1).count();
    _stats.drawMs = std::chrono::duration<float, std::milli>(t3 - t2).count();

    _ringSlot = (slot + 1) % UploadedBuffers::kFrameRingSlots;
}

void Pipeline::renderPick(osg::GLExtensions* g, const float viewProj[16],
                          const float frustum[24], const float cameraPos[3],
                          const std::vector<uint8_t>& tileActivation,
                          PickTarget* target, float ndcX, float ndcY)
{
    (void)cameraPos;
    if (!_initialized || !target) return;

    // The pick pass uses its own count/command buffers so that a click never
    // disturbs the ring slot that the main draw is about to consume.
    // Ensure GPU data is resident for active tiles.
    ensureResidency(g, tileActivation);
    // Picking never degrades: full geometry for every visible instance.
    resetSlot(g, _buffers.pickCountSsbo, _buffers.pickCommandSsbo);
    cull(g, viewProj, frustum, tileActivation,
         _buffers.pickCountSsbo, _buffers.pickCommandSsbo, /*allowProxy=*/false);

    float pickViewProj[16];
    makePickViewProj(viewProj, ndcX, ndcY, pickViewProj);

    target->bind(g);
    ::glViewport(0, 0, target->fboWidth(), target->fboHeight());
    ::glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    g->glUseProgram(_pickProgram);
    if (_uViewProjPick >= 0) g->glUniformMatrix4fv(_uViewProjPick, 1, GL_FALSE, pickViewProj);
    // The pick program shares instance.vert; colors are never read here
    // (pick.frag writes the instance id only, and the R32UI target must
    // never blend). uProxyDraw stays -1 so the proxy path is dead code in
    // this pass even while an interaction frame armed it.
    if (_uHasColorsPick >= 0) g->glUniform1i(_uHasColorsPick, 0);
    if (_uProxyDrawPick >= 0) g->glUniform1i(_uProxyDrawPick, -1);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);

    g->glBindVertexArray(_buffers.vao);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.pickCommandSsbo);
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    target->unbind(g);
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

void Pipeline::setVisible(uint32_t instanceId, bool visible, osg::GLExtensions* g)
{
    if (instanceId >= _buffers.instanceCount) return;
    const uint32_t value = visible ? 1u : 0u;
    const size_t offset = instanceId * sizeof(InstanceRecord)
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
    // SSAO shares this teardown path: both effects consume the depth copy.
    if (_ssaoTex) ::glDeleteTextures(1, &_ssaoTex);
    _ssaoTex = 0;
    _ssaoW = _ssaoH = 0;
    if (_emptyVao) g->glDeleteVertexArrays(1, &_emptyVao);
    _emptyVao = 0;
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
    g->glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    g->glBindFramebuffer(GL_DRAW_FRAMEBUFFER, _depthFbo);
    g->glBlitFramebuffer(0, 0, width, height, 0, 0, width, height,
                         GL_DEPTH_BUFFER_BIT, GL_NEAREST);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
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
    g->glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, _depthTex);
    if (s.uSsaoDepth >= 0) g->glUniform1i(s.uSsaoDepth, 0);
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
    g->glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, _ssaoTex);
    if (s.uSsaoAo >= 0) g->glUniform1i(s.uSsaoAo, 0);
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
    g->glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, _depthTex);
    if (s.uHizDepth >= 0) g->glUniform1i(s.uHizDepth, 0);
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
    // Tiles inside the frustum are "recently seen": the eviction pass below
    // must never reclaim one that is on screen right now.
    if (_hasViewProj)
    {
        const size_t tiles = _tilePriority.size();
        for (size_t t = 0; t < tiles; ++t)
            if (_tilePriority[t] > 0.0f)
                _lastVisibleTime[t] = _nowSeconds;
    }
    const float dx = eye[0] - _lastEye[0];
    const float dy = eye[1] - _lastEye[1];
    const float dz = eye[2] - _lastEye[2];
    if (!_orderValid || dx * dx + dy * dy + dz * dz > _resortRadiusSq)
    {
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

                // A: projected AABB area in pixels.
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
                    const float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                    if (cw <= 1e-5f)
                    {
                        ++behind;
                        continue;
                    }
                    const float px = (cx / cw) * halfW;
                    const float py = (cy / cw) * halfH;
                    minX = std::min(minX, px);
                    maxX = std::max(maxX, px);
                    minY = std::min(minY, py);
                    maxY = std::max(maxY, py);
                }
                if (behind == 8)
                    _tilePriority[t] = 0.0f;
                else if (behind > 0)
                    _tilePriority[t] = 2.0e9f; // camera inside this tile
                else
                    _tilePriority[t] = std::max((maxX - minX) * (maxY - minY), 1e-3f);
            }
        }

        std::sort(_tileOrder.begin(), _tileOrder.end(), [this, &eye](uint32_t a, uint32_t b) {
            // Screen-space area first: the budget follows what covers pixels.
            if (_hasViewProj)
            {
                const float pa = _tilePriority[a];
                const float pb = _tilePriority[b];
                if (pa != pb) return pa > pb;
            }
            // Fallback / tie-break: angular size (half-diagonal over clamped
            // eye distance). Kept so files without a view-projection input -
            // legacy buckets, headless callers - still order sensibly.
            float da2 = 0.0f;
            float db2 = 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                const float va = std::max(std::fabs(eye[c] - _tileCenter[a * 3 + c]) - _tileHalf[a * 3 + c], 0.0f);
                const float vb = std::max(std::fabs(eye[c] - _tileCenter[b * 3 + c]) - _tileHalf[b * 3 + c], 0.0f);
                da2 += va * va;
                db2 += vb * vb;
            }
            const float ha = _tileHalfDiag[a];
            const float hb = _tileHalfDiag[b];
            if (ha > 0.0f || hb > 0.0f)
            {
                const float pa = ha * std::sqrt(db2);
                const float pb = hb * std::sqrt(da2);
                if (pa != pb) return pa > pb;
            }
            else if (da2 != db2)
            {
                return da2 < db2;
            }
            return a < b;
        });
        _orderValid = true;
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
    const int passes = _hasOcclusionMask ? 2 : 1;
    for (int pass = 0; pass < passes; ++pass)
    {
        for (size_t i = 0; i < _tileOrder.size() && activated < _budget; ++i)
        {
            const uint32_t tile = _tileOrder[i];
            if (_tileActivation[tile]) continue;
            const bool maskedOut = _hasOcclusionMask && _tileOcclusionMask[tile] == 0;
            if (pass == 0 ? maskedOut : !maskedOut) continue;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f)
                break;
            // Working-set cap: once the cap is reached, only on-screen tiles may
            // still consume budget. Off-screen tiles would be evicted again in
            // the same update, so loading them would be pure churn.
            if (_maxActive > 0 && _activeInstances >= _maxActive &&
                (!_hasViewProj || _tilePriority[tile] <= 0.0f))
                continue;
            _tileActivation[tile] = 1;
            activated += _tileInstanceCount[tile];
            _activeInstances += _tileInstanceCount[tile];
            ++_activeTiles;
        }
        if (activated >= _budget) break;
    }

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

    // Reclaim: bound the working set by deactivating tiles that are off
    // screen and have been for a while. Visible tiles never leave, so the
    // image cannot change; when the camera returns, they stream back in
    // through the normal priority walk. This is what keeps a long orbit over
    // a 10M model from activating every tile it flies past.
    _evictedLastUpdate = 0;
    static const bool evictDebug = std::getenv("FVM_EVICT_DEBUG") != nullptr;
    if (evictDebug && (_frameIndex % 60) == 0)
    {
        size_t off = 0, cand = 0;
        for (size_t t = 0; t < _tileActivation.size(); ++t)
        {
            if (!_tileActivation[t]) continue;
            if (_tilePriority[t] <= 0.0f)
            {
                ++off;
                if (_nowSeconds - _lastVisibleTime[t] > 3.0) ++cand;
            }
        }
        std::printf("[evict] frame=%llu active=%zu max=%zu viewproj=%d off=%zu cand=%zu\n",
                    (unsigned long long)_frameIndex, _activeInstances, _maxActive,
                    _hasViewProj ? 1 : 0, off, cand);
    }
    if (_maxActive > 0 && _hasViewProj && _activeInstances > _maxActive)
    {
        const double kGraceSeconds = _evictGraceSeconds;
        constexpr size_t kMaxEvictionsPerUpdate = 1024;
        for (size_t t = 0;
             t < _tileActivation.size() && _activeInstances > _maxActive &&
             _evictedLastUpdate < kMaxEvictionsPerUpdate;
             ++t)
        {
            if (!_tileActivation[t]) continue;
            if (_tilePriority[t] > 0.0f) continue;                // on screen
            if (_nowSeconds - _lastVisibleTime[t] <= kGraceSeconds) continue;
            _tileActivation[t] = 0;
            _activeInstances -= _tileInstanceCount[t];
            --_activeTiles;
            ++_evictedLastUpdate;
            ++_evictedTotal;
        }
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
