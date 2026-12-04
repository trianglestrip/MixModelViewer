#include "pipeline.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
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
void makePickViewProj(const float viewProj[16], int windowWidth, int windowHeight,
                      int pickX, int pickY, float out[16])
{
    const float w = static_cast<float>(windowWidth);
    const float h = static_cast<float>(windowHeight);
    // The viewer reports the cursor with the origin in the top-left corner.
    const float glY = static_cast<float>(windowHeight - 1 - pickY);
    const float cx = 2.0f * (static_cast<float>(pickX) + 0.5f) / w - 1.0f;
    const float cy = 2.0f * (glY + 0.5f) / h - 1.0f;

    const float zoom[16] = {
        w, 0.0f, 0.0f, 0.0f,
        0.0f, h, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        -w * cx, -h * cy, 0.0f, 1.0f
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
    s.uSelectedId = uniformLocation(g, s.draw, "uSelectedId");
    s.uHasColors = uniformLocation(g, s.draw, "uHasColors");
    s.uHasColorsPick = uniformLocation(g, s.pick, "uHasColors");
    s.uRoughness = uniformLocation(g, s.draw, "uRoughness");
    s.uMetalness = uniformLocation(g, s.draw, "uMetalness");
    s.ready = true;
    return true;
}

bool Pipeline::initialize(osg::GLExtensions* g, std::string* error)
{
    if (_initialized) return true;

    if (!upload(g, _model, &_buffers, error))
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
        _uSelectedId = s.uSelectedId;
        _uHasColors = s.uHasColors;
        _uRoughness = s.uRoughness;
        _uMetalness = s.uMetalness;
        _uHasColorsPick = s.uHasColorsPick;
    }

    _ringCounts.assign(std::max<size_t>(1, _buffers.geometryCount), 0);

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
        g->glGenQueries(kTimerSlots, _tsA);
        g->glGenQueries(kTimerSlots, _tsB);
        _timerActive = true;
    }

    _stats.totalInstances = _buffers.instanceCount;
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
    for (unsigned int& q : _timerQuery)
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
    _timerActive = false;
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
    // One thread per geometry or per tile, whichever array is larger: the
    // count array and the command array have the same element count, and the
    // tile visibility flags ride along in the same dispatch.
    const size_t resetItems = std::max(_buffers.geometryCount, _buffers.tileCount);
    const uint32_t groups = (static_cast<uint32_t>(std::max<size_t>(resetItems, 1)) + 63) / 64;
    if (groups > 0) g->glDispatchCompute(groups, 1, 1);
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

void Pipeline::setExternalTileMask(std::vector<uint32_t> mask)
{
    _externalTileMask = std::move(mask);
}

void Pipeline::cull(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const std::vector<uint8_t>& tileActivation,
                    unsigned int countBuffer, unsigned int commandBuffer)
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
    if (!_externalTileMask.empty() && _buffers.tileCount > 0)
    {
        // CPU-computed mask (frustum + software occlusion, see
        // OcclusionCuller): overwrite what the reset pass cleared and skip
        // the GPU tile dispatch entirely. Phase 2 must read the mask, so
        // allVisible is forced off.
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.tileVisibleSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(std::min(_externalTileMask.size(), _buffers.tileCount) * sizeof(uint32_t)),
                           _externalTileMask.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        allVisible = false;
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
    _externalTileMask.clear();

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
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.tileActivationSsbo);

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
    if (!tileActivation.empty())
    {
        // Activation flags go through an SSBO (binding 8) instead of a
        // 1024-element uniform array: NVIDIA's GLSL->HLSL translator caps
        // constant registers at 1024 and failed to link the compute program
        // on GeForce MX550 with C6020. The staging array lives on the
        // pipeline so the frame loop does not hit the allocator 100x/second.
        _tileUniform.assign(1024, 0);
        std::copy(tileActivation.begin(),
                  tileActivation.begin() + std::min<size_t>(1024, tileActivation.size()),
                  _tileUniform.begin());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.tileActivationSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(1024 * sizeof(uint32_t)),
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
                      uint32_t selectedId, const PbrStyle& pbr)
{
    if (!_initialized) return;

    const int slot = _ringSlot;

    const auto t0 = std::chrono::high_resolution_clock::now();
    // Time the whole cull region on the GPU: the CPU submit cost below is
    // microseconds, the dispatch execution is what actually costs frame time.
    if (_timerActive) g->glBeginQuery(GL_TIME_ELAPSED, _timerQuery[_timerSlot]);
    resetSlot(g, _buffers.countSsbo[slot], _buffers.commandSsbo[slot]);
    const auto t1 = std::chrono::high_resolution_clock::now();
    cull(g, viewProj, frustum, tileActivation, _buffers.countSsbo[slot], _buffers.commandSsbo[slot]);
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

    // --- Draw pass -------------------------------------------------------
    g->glUseProgram(_drawProgram);
    if (_uViewProjDraw >= 0) g->glUniformMatrix4fv(_uViewProjDraw, 1, GL_FALSE, viewProj);
    if (_uCameraPos >= 0) g->glUniform3fv(_uCameraPos, 1, cameraPos);
    if (_uSelectedId >= 0) g->glUniform1ui(_uSelectedId, selectedId);
    if (_uHasColors >= 0) g->glUniform1i(_uHasColors, _buffers.hasColors ? 1 : 0);
    if (_uRoughness >= 0) g->glUniform1f(_uRoughness, pbr.roughness);
    if (_uMetalness >= 0) g->glUniform1f(_uMetalness, pbr.metalness);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);

    g->glBindVertexArray(_buffers.vao);
    // Critical: indirect commands come from GL_DRAW_INDIRECT_BUFFER, not SSBO.
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
    // Approximate per-instance transparency: alpha blending with depth
    // writes kept on. Fully opaque scenes are unaffected (alpha = 1 makes
    // the blend an identity), transparent-on-top still blends, but a
    // transparent surface drawn BEFORE something behind it hides that
    // geometry - no sort, documented v1 limitation (roadmap 3.2a).
    if (_buffers.hasColors)
    {
        ::glEnable(GL_BLEND);
        ::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    }
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
    if (_buffers.hasColors) ::glDisable(GL_BLEND);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    const auto t3 = std::chrono::high_resolution_clock::now();
    _stats.totalInstances = _buffers.instanceCount;
    _stats.drawCalls = 1;
    _stats.resetMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
    _stats.cullMs = std::chrono::duration<float, std::milli>(t2 - t1).count();
    _stats.drawMs = std::chrono::duration<float, std::milli>(t3 - t2).count();

    _ringSlot = (slot + 1) % UploadedBuffers::kFrameRingSlots;
}

void Pipeline::renderPick(osg::GLExtensions* g, const float viewProj[16],
                          const float frustum[24], const float cameraPos[3],
                          const std::vector<uint8_t>& tileActivation,
                          PickTarget* target, int pickX, int pickY)
{
    (void)cameraPos;
    if (!_initialized || !target) return;

    // The pick pass uses its own count/command buffers so that a click never
    // disturbs the ring slot that the main draw is about to consume.
    resetSlot(g, _buffers.pickCountSsbo, _buffers.pickCommandSsbo);
    cull(g, viewProj, frustum, tileActivation, _buffers.pickCountSsbo, _buffers.pickCommandSsbo);

    float pickViewProj[16];
    makePickViewProj(viewProj, target->width(), target->height(), pickX, pickY, pickViewProj);

    target->bind(g);
    ::glViewport(0, 0, target->fboWidth(), target->fboHeight());
    ::glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    g->glUseProgram(_pickProgram);
    if (_uViewProjPick >= 0) g->glUniformMatrix4fv(_uViewProjPick, 1, GL_FALSE, pickViewProj);
    // The pick program shares instance.vert; colors are never read here
    // (pick.frag writes the instance id only, and the R32UI target must
    // never blend).
    if (_uHasColorsPick >= 0) g->glUniform1i(_uHasColorsPick, 0);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.colorSsbo);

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
    _stats.submittedInstances = total;
    _stats.readbackValid = true;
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
        _stats.submittedInstances = total;
        _stats.readbackValid = true;
        if (out) *out = total;

        g->glDeleteSync(fence);
        _ringFence[slot] = nullptr;
        return true;
    }
    return false;
}

bool Pipeline::pollGpuCullMs(osg::GLExtensions* g)
{
    if (!_timerActive) return false;

    // Walk the ring and take the first result the GPU has already finished.
    // Results arrive in submission order, but probing all slots is cheap and
    // tolerant of a query that is still open.
    for (int i = 0; i < kTimerSlots; ++i)
    {
        GLuint available = GL_FALSE;
        g->glGetQueryObjectuiv(_timerQuery[i], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) continue;

        GLuint64 ns = 0;
        g->glGetQueryObjectui64v(_timerQuery[i], GL_QUERY_RESULT, &ns);
        _stats.gpuCullMsSum += static_cast<double>(ns) / 1.0e6;
        ++_stats.gpuCullSamples;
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

    // Re-sort when the eye moves beyond 5% of the scene diagonal: below that
    // threshold the priority order barely changes and skipping the
    // O(T log T) sort keeps the per-frame cost flat.
    _resortRadiusSq = 0.05f * 0.05f * sceneDiag2;
    if (_resortRadiusSq <= 0.0f) _resortRadiusSq = 1e-6f;
}

const std::vector<uint8_t>& ProgressiveScheduler::update(const float eye[3])
{
    const float dx = eye[0] - _lastEye[0];
    const float dy = eye[1] - _lastEye[1];
    const float dz = eye[2] - _lastEye[2];
    if (!_orderValid || dx * dx + dy * dy + dz * dz > _resortRadiusSq)
    {
        _lastEye[0] = eye[0];
        _lastEye[1] = eye[1];
        _lastEye[2] = eye[2];
        // Highest-priority first, matching the Navisworks priority traversal
        // (NAVISWORKS_PIPELINE 4.1, P = f(D, A, V)): priority approximates
        // the tile's on-screen angular size, half-diagonal over the clamped
        // eye distance - big, near tiles stream in first and "the per-frame
        // budget is spent on the highest-priority content". Compared
        // cross-multiplied (ha * db > hb * da) to avoid division; interior
        // tiles (distance 0) rank first, both-zero legacy buckets fall back
        // to the old nearest-first distance order, and the id tie-break
        // keeps the order deterministic across frames with the same eye.
        std::sort(_tileOrder.begin(), _tileOrder.end(), [this, &eye](uint32_t a, uint32_t b) {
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

    // Activation is monotonic and order changes never reset already-active
    // tiles; the cursor walks the (re-sorted) order and budget only limits
    // how many NEW instances this call may activate. The full active set is
    // always returned - interaction throttles the budget upstream (frame
    // loop), it never hides geometry.
    size_t activated = 0;
    while (_cursor < _tileOrder.size() && activated < _budget)
    {
        const uint32_t tile = _tileOrder[_cursor++];
        if (_tileActivation[tile]) continue;
        _tileActivation[tile] = 1;
        activated += _tileInstanceCount[tile];
        _activeInstances += _tileInstanceCount[tile];
    }
    return _tileActivation;
}

} // namespace gpu
