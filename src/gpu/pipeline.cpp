// windows.h first: wglGetProcAddress (see copyBufferSubData below) needs
// it, and putting it before the GL headers gives glcorearb.h the canonical
// Windows APIENTRY. NOMINMAX is also set globally in CMakeLists.txt; the
// guard keeps this translation unit safe when compiled outside the project.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"
#include "pipeline_internal.h"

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
    // Uniform locations resolved from one table (program, name, destination)
    // instead of a line per location; destinations are SharedPrograms fields.
    struct UniformSlot { unsigned int program; const char* name; int* dst; };
    const UniformSlot uniformSlots[] = {
        {s.gather, "uChunkSize", &s.uGatherChunkSize},
        {s.gather, "uChunkCount", &s.uGatherChunkCount},
        {s.gather, "uInstanceCount", &s.uGatherInstanceCount},
        {s.gather, "uInstancePtr", &s.uGatherInstancesRef},
        {s.gather, "uPageTablePtr", &s.uGatherPageTableRef},
        {s.gather, "uUseBindlessBuffers", &s.uGatherUseBindless},
        {s.gather, "uRescueCountBase", &s.uGatherRescueCountBase},
        {s.draw, "uUseInstanceAttributes", &s.uUseInstanceAttributesDraw},
        {s.pick, "uUseInstanceAttributes", &s.uUseInstanceAttributesPick},
        {s.draw, "uCameraPos", &s.uCameraPos},
        {s.draw, "uHasColors", &s.uHasColors},
        {s.pick, "uHasColors", &s.uHasColorsPick},
        {s.draw, "uHasMaterials", &s.uHasMaterials},
        {s.pick, "uHasMaterials", &s.uHasMaterialsPick},
        {s.draw, "uHasTriColors", &s.uHasTriColors},
        {s.pick, "uHasTriColors", &s.uHasTriColorsPick},
        {s.draw, "uTextures0", &s.uTextures0},
        {s.draw, "uTextures1", &s.uTextures1},
        {s.draw, "uHasTextures", &s.uHasTextures},
        {s.cull, "uLodPx", &s.uLodPx},
        {s.cull, "uPixelScale", &s.uPixelScale},
        {s.cull, "uCameraPos", &s.uCameraPosCull},
        {s.cull, "uProxyCmdIndex", &s.uProxyCmdIndex},
        {s.draw, "uProxyDraw", &s.uProxyDraw},
        {s.pick, "uProxyDraw", &s.uProxyDrawPick},
        {s.cull, "uEdgeCmdBase", &s.uEdgeCmdBase},
        {s.draw, "uEdgeMode", &s.uEdgeMode},
        {s.draw, "uMono", &s.uMono},
        {s.draw, "uMonoAlbedo", &s.uMonoAlbedo},
        {s.draw, "uLightDir", &s.uLightDir},
        {s.draw, "uLightIntensity", &s.uLightIntensity},
        {s.cull, "uIsolate", &s.uIsolate},
        {s.draw, "uRoughness", &s.uRoughness},
        {s.draw, "uMetalness", &s.uMetalness},
    };
    for (const UniformSlot& slot : uniformSlots)
        *slot.dst = uniformLocation(g, slot.program, slot.name);
    s.ready = true;
    return true;
}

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
        // Uniform locations copied from the shared programs by table
        // (destination member, source member) instead of one line each.
        struct UniformCopy { int Pipeline::*dst; int SharedPrograms::*src; };
        const UniformCopy uniformCopies[] = {
            {&Pipeline::_uViewProjCull, &SharedPrograms::uViewProjCull},
            {&Pipeline::_uFrustum, &SharedPrograms::uFrustum},
            {&Pipeline::_uDisableFrustum, &SharedPrograms::uDisableFrustum},
            {&Pipeline::_uActiveTiles, &SharedPrograms::uActiveTiles},
            {&Pipeline::_uFrustumTile, &SharedPrograms::uFrustumTile},
            {&Pipeline::_uDisableFrustumTile, &SharedPrograms::uDisableFrustumTile},
            {&Pipeline::_uHasTiles, &SharedPrograms::uHasTiles},
            {&Pipeline::_uAllVisible, &SharedPrograms::uAllVisible},
            {&Pipeline::_uRetestOccluded, &SharedPrograms::uRetestOccluded},
            {&Pipeline::_uCommandBase, &SharedPrograms::uCommandBase},
            {&Pipeline::_uCountBase, &SharedPrograms::uCountBase},
            {&Pipeline::_uRescuePass, &SharedPrograms::uRescuePass},
            {&Pipeline::_uGroupsPerTile, &SharedPrograms::uGroupsPerTile},
            {&Pipeline::_uTileCount, &SharedPrograms::uTileCount},
            {&Pipeline::_uTileSize, &SharedPrograms::uTileSize},
            {&Pipeline::_uInstanceCount, &SharedPrograms::uInstanceCount},
            {&Pipeline::_uViewProjDraw, &SharedPrograms::uViewProjDraw},
            {&Pipeline::_uPrevViewProj, &SharedPrograms::uPrevViewProjDraw},
            {&Pipeline::_uChunkSizeCull, &SharedPrograms::uChunkSizeCull},
            {&Pipeline::_uChunkCountCull, &SharedPrograms::uChunkCountCull},
            {&Pipeline::_uChunkSizeDraw, &SharedPrograms::uChunkSizeDraw},
            {&Pipeline::_uChunkCountDraw, &SharedPrograms::uChunkCountDraw},
            {&Pipeline::_uInstancesRefCull, &SharedPrograms::uInstancesRefCull},
            {&Pipeline::_uPageTableRefCull, &SharedPrograms::uPageTableRefCull},
            {&Pipeline::_uUseBindlessCull, &SharedPrograms::uUseBindlessCull},
            {&Pipeline::_uInstancesRefDraw, &SharedPrograms::uInstancesRefDraw},
            {&Pipeline::_uPageTableRefDraw, &SharedPrograms::uPageTableRefDraw},
            {&Pipeline::_uUseBindlessDraw, &SharedPrograms::uUseBindlessDraw},
            {&Pipeline::_uGatherChunkSize, &SharedPrograms::uGatherChunkSize},
            {&Pipeline::_uGatherChunkCount, &SharedPrograms::uGatherChunkCount},
            {&Pipeline::_uGatherInstanceCount, &SharedPrograms::uGatherInstanceCount},
            {&Pipeline::_uGatherInstancesRef, &SharedPrograms::uGatherInstancesRef},
            {&Pipeline::_uGatherPageTableRef, &SharedPrograms::uGatherPageTableRef},
            {&Pipeline::_uGatherUseBindless, &SharedPrograms::uGatherUseBindless},
            {&Pipeline::_uGatherRescueCountBase, &SharedPrograms::uGatherRescueCountBase},
            {&Pipeline::_uUseInstanceAttributesDraw, &SharedPrograms::uUseInstanceAttributesDraw},
            {&Pipeline::_uUseInstanceAttributesPick, &SharedPrograms::uUseInstanceAttributesPick},
            {&Pipeline::_uViewProjPick, &SharedPrograms::uViewProjPick},
            {&Pipeline::_uCameraPos, &SharedPrograms::uCameraPos},
            {&Pipeline::_uHasColors, &SharedPrograms::uHasColors},
            {&Pipeline::_uRoughness, &SharedPrograms::uRoughness},
            {&Pipeline::_uMetalness, &SharedPrograms::uMetalness},
            {&Pipeline::_uHasColorsPick, &SharedPrograms::uHasColorsPick},
            {&Pipeline::_uHasMaterials, &SharedPrograms::uHasMaterials},
            {&Pipeline::_uHasMaterialsPick, &SharedPrograms::uHasMaterialsPick},
            {&Pipeline::_uHasTriColors, &SharedPrograms::uHasTriColors},
            {&Pipeline::_uHasTriColorsPick, &SharedPrograms::uHasTriColorsPick},
            {&Pipeline::_uTextures, &SharedPrograms::uTextures0},
            {&Pipeline::_uTextures1, &SharedPrograms::uTextures1},
            {&Pipeline::_uHasTextures, &SharedPrograms::uHasTextures},
            {&Pipeline::_uProxyDraw, &SharedPrograms::uProxyDraw},
            {&Pipeline::_uProxyDrawPick, &SharedPrograms::uProxyDrawPick},
            {&Pipeline::_uEdgeCmdBase, &SharedPrograms::uEdgeCmdBase},
            {&Pipeline::_uEdgeMode, &SharedPrograms::uEdgeMode},
            {&Pipeline::_uMono, &SharedPrograms::uMono},
            {&Pipeline::_uMonoAlbedo, &SharedPrograms::uMonoAlbedo},
            {&Pipeline::_uLightDir, &SharedPrograms::uLightDir},
            {&Pipeline::_uLightIntensity, &SharedPrograms::uLightIntensity},
            {&Pipeline::_uIsolate, &SharedPrograms::uIsolate},
        };
        for (const UniformCopy& c : uniformCopies) this->*c.dst = s.*c.src;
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

void Pipeline::bindDrawBuffers(osg::GLExtensions* g)
{
    // The rescue cull, gather compute and Hi-Z passes between the main draw
    // and the rescue / transparent draws rebind several of these units
    // (5, 7, texture units 4/5...), so those later draws must re-run this
    // instead of trusting the main draw's bindings - previously they read
    // gather/geometry buffers in place of the records/colors expected.
    // Bindless buffer (NV_shader_buffer_load): buffers resident + GPU addresses acquired (enabled/checked).
    // SSBO binding stays name-based for correctness (address-range/pointer paths not viable on this stack).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);
    // Per-face colors (bindings 8/9), read by vertex/fragment under uHasTriColors.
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

    bindDrawBuffers(g);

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
                bindDrawBuffers(g);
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
        bindDrawBuffers(g);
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

    // Same binding set as the draw pass (superset is harmless for the pick
    // program, which only reads the gated entries).
    bindDrawBuffers(g);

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

} // namespace gpu
