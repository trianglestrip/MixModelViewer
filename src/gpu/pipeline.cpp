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

int uniformLocation(osg::GLExtensions* g, unsigned int program, const char* name)
{
    return g->glGetUniformLocation(program, name);
}

} // namespace

Pipeline::Pipeline(const fvm::Model& model) : _model(model) {}

Pipeline::~Pipeline() = default;

bool Pipeline::initialize(osg::GLExtensions* g, std::string* error)
{
    if (_initialized) return true;

    if (!upload(g, _model, &_buffers, error))
    {
        if (error && error->empty()) *error = "GPU buffer upload failed";
        return false;
    }

    std::string source;
    unsigned int cullShader = 0, vertShader = 0, fragShader = 0, pickShader = 0;

    if (!loadFile("shaders/cull.comp.glsl", &source))
    {
        if (error) *error = "cull shader not found at shaders/cull.comp.glsl (cwd mismatch)";
        return false;
    }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &cullShader, error))
    {
        if (error) *error = "cull compile: " + *error;
        return false;
    }
    if (!linkComputeProgram(g, cullShader, &_cullProgram, error))
    {
        if (error && error->empty()) *error = "cull program link failed (no log)";
        return false;
    }

    if (!loadFile("shaders/instance.vert.glsl", &source)) { if (error) *error = "vert shader not found"; return false; }
    if (!compileShader(g, GL_VERTEX_SHADER, source.c_str(), &vertShader, error))
    { if (error) *error = "vert compile: " + *error; return false; }
    if (!loadFile("shaders/instance.frag.glsl", &source)) { if (error) *error = "frag shader not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &fragShader, error))
    { if (error) *error = "frag compile: " + *error; return false; }
    if (!linkProgram(g, vertShader, fragShader, &_drawProgram, error))
    { if (error) *error = "draw link: " + *error; return false; }

    if (!loadFile("shaders/pick.frag.glsl", &source)) { if (error) *error = "pick shader not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &pickShader, error))
    { if (error) *error = "pick compile: " + *error; return false; }
    if (!linkProgram(g, vertShader, pickShader, &_pickProgram, error))
    { if (error) *error = "pick link: " + *error; return false; }

    _uViewProjCull = uniformLocation(g, _cullProgram, "uViewProj");
    _uFrustum = uniformLocation(g, _cullProgram, "uFrustum");
    _uDisableFrustum = uniformLocation(g, _cullProgram, "uDisableFrustum");
    _uActiveTiles = uniformLocation(g, _cullProgram, "uActiveTileCount");
    _uTileActivation = uniformLocation(g, _cullProgram, "uTileActivation[0]");
    _uViewProjDraw = uniformLocation(g, _drawProgram, "uViewProj");
    _uViewProjPick = uniformLocation(g, _pickProgram, "uViewProj");
    _uCameraPos = uniformLocation(g, _drawProgram, "uCameraPos");
    _uSelectedId = uniformLocation(g, _drawProgram, "uSelectedId");

    _stats.totalInstances = _buffers.instanceCount;
    _initialized = true;
    return true;
}

void Pipeline::release(osg::GLExtensions* g)
{
    if (!_initialized) return;
    g->glDeleteProgram(_cullProgram);
    g->glDeleteProgram(_drawProgram);
    g->glDeleteProgram(_pickProgram);
    _buffers.destroy(g);
    _initialized = false;
}

void Pipeline::cull(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const std::vector<uint8_t>& tileActivation)
{
    clearCounts(g, _buffers);
    g->glUseProgram(_cullProgram);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.countSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, _buffers.commandSsbo);

    if (_uViewProjCull >= 0) g->glUniformMatrix4fv(_uViewProjCull, 1, GL_FALSE, viewProj);
    if (_uFrustum >= 0) g->glUniform4fv(_uFrustum, 6, frustum);
    if (_uDisableFrustum >= 0) g->glUniform1ui(_uDisableFrustum, _frustumCulling ? 0u : 1u);

    const uint32_t activeTiles = static_cast<uint32_t>(tileActivation.size());
    if (_uActiveTiles >= 0) g->glUniform1ui(_uActiveTiles, activeTiles);
    if (_uTileActivation >= 0 && !tileActivation.empty())
    {
        std::vector<uint32_t> tiles(256, 0);
        std::copy(tileActivation.begin(),
                  tileActivation.begin() + std::min<size_t>(256, tileActivation.size()),
                  tiles.begin());
        g->glUniform1uiv(_uTileActivation, 256, tiles.data());
    }

    const uint32_t groups = (static_cast<uint32_t>(_buffers.instanceCount) + 127) / 128;
    g->glDispatchCompute(groups, 1, 1);
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

void Pipeline::render(osg::GLExtensions* g, const float viewProj[16],
                      const float frustum[24], const float cameraPos[3],
                      const std::vector<uint8_t>& tileActivation,
                      uint32_t selectedId)
{
    if (!_initialized) return;

    const auto t0 = std::chrono::high_resolution_clock::now();
    cull(g, viewProj, frustum, tileActivation);
    const auto t1 = std::chrono::high_resolution_clock::now();

    // --- Draw pass -------------------------------------------------------
    g->glUseProgram(_drawProgram);
    if (_uViewProjDraw >= 0) g->glUniformMatrix4fv(_uViewProjDraw, 1, GL_FALSE, viewProj);
    if (_uCameraPos >= 0) g->glUniform3fv(_uCameraPos, 1, cameraPos);
    if (_uSelectedId >= 0) g->glUniform1ui(_uSelectedId, selectedId);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);

    g->glBindVertexArray(_buffers.vao);
    // Critical: indirect commands come from GL_DRAW_INDIRECT_BUFFER, not SSBO.
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo);
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
    g->glBindVertexArray(0);

    const auto t2 = std::chrono::high_resolution_clock::now();
    _stats.totalInstances = _buffers.instanceCount;
    _stats.drawCalls = 1;
    _stats.cullMs = std::chrono::duration<float, std::milli>(t1 - t0).count();
    _stats.drawMs = std::chrono::duration<float, std::milli>(t2 - t1).count();
}

void Pipeline::renderPick(osg::GLExtensions* g, const float viewProj[16],
                          const float frustum[24], const float cameraPos[3],
                          const std::vector<uint8_t>& tileActivation,
                          PickTarget* target)
{
    (void)cameraPos;
    if (!_initialized || !target) return;
    cull(g, viewProj, frustum, tileActivation);

    target->bind(g);
    ::glViewport(0, 0, target->width(), target->height());
    ::glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

    g->glUseProgram(_pickProgram);
    if (_uViewProjPick >= 0) g->glUniformMatrix4fv(_uViewProjPick, 1, GL_FALSE, viewProj);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);

    g->glBindVertexArray(_buffers.vao);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo);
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
    std::vector<uint32_t> counts(_buffers.geometryCount, 0);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.countSsbo);
    g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                          counts.size() * sizeof(uint32_t), counts.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    uint64_t total = 0;
    for (uint32_t c : counts) total += c;
    _stats.submittedInstances = total;
    _stats.readbackValid = true;
    return total;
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
    _width = width;
    _height = height;
    g->glGenFramebuffers(1, &_fbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);

    ::glGenTextures(1, &_color);
    ::glBindTexture(GL_TEXTURE_2D, _color);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_R32UI, width, height, 0,
                   GL_RED_INTEGER, GL_UNSIGNED_INT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                              GL_TEXTURE_2D, _color, 0);

    g->glGenRenderbuffers(1, &_depth);
    g->glBindRenderbuffer(GL_RENDERBUFFER, _depth);
    g->glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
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

uint32_t PickTarget::read(osg::GLExtensions* g, int x, int y)
{
    g->glBindFramebuffer(GL_FRAMEBUFFER, _fbo);
    uint32_t value = 0;
    ::glReadPixels(x, _height - 1 - y, 1, 1, GL_RED_INTEGER, GL_UNSIGNED_INT, &value);
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return value;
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

const std::string PropertyQuery::kEmpty;

PropertyQuery::PropertyQuery(const fvm::Model& model) : _model(model)
{
    for (uint32_t i = 0; i < static_cast<uint32_t>(model.instances.size()); ++i)
    {
        _instanceToProperty[i] = model.instances[i].propertyId;
    }
}

const fvm::PropertyRecord* PropertyQuery::get(uint32_t instanceId) const
{
    const auto it = _instanceToProperty.find(instanceId);
    if (it == _instanceToProperty.end()) return nullptr;
    if (it->second >= _model.properties.size()) return nullptr;
    return &_model.properties[it->second];
}

const std::string* PropertyQuery::getValue(uint32_t instanceId, const std::string& key) const
{
    const fvm::PropertyRecord* record = get(instanceId);
    if (!record) return nullptr;
    const auto it = record->values.find(key);
    return it == record->values.end() ? nullptr : &it->second;
}

const std::string& PropertyQuery::name(uint32_t instanceId) const
{
    const fvm::PropertyRecord* record = get(instanceId);
    return record ? record->name : kEmpty;
}

// ---------------------------------------------------------------------------
// ProgressiveScheduler
// ---------------------------------------------------------------------------

ProgressiveScheduler::ProgressiveScheduler(const fvm::Model& model, size_t budget)
    : _model(model), _budget(budget)
{
    uint32_t maxTile = 0;
    for (const fvm::Instance& inst : model.instances) maxTile = std::max(maxTile, inst.tileId);
    _tileActivation.assign(maxTile + 1, 0);
    _tileOrder.resize(maxTile + 1);
    _tileInstanceCount.assign(maxTile + 1, 0);
    for (uint32_t t = 0; t <= maxTile; ++t) _tileOrder[t] = t;
    // Precompute per-tile counts once: update() is then O(tiles) instead of O(N).
    for (const fvm::Instance& inst : model.instances)
    {
        if (inst.tileId <= maxTile) ++_tileInstanceCount[inst.tileId];
    }
}

const std::vector<uint8_t>& ProgressiveScheduler::update(uint32_t cameraTileHint)
{
    if (!_sorted)
    {
        std::stable_sort(_tileOrder.begin(), _tileOrder.end(),
                         [cameraTileHint](uint32_t a, uint32_t b) {
            return std::abs(static_cast<int32_t>(a) - static_cast<int32_t>(cameraTileHint))
                 < std::abs(static_cast<int32_t>(b) - static_cast<int32_t>(cameraTileHint));
        });
        _sorted = true;
    }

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
