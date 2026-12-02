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
    unsigned int resetShader = 0, cullShader = 0, vertShader = 0, fragShader = 0, pickShader = 0;

    if (!loadFile(resolveShaderPath("reset.comp.glsl"), &source))
    {
        if (error) *error = "reset shader not found (looked next to the executable and in ./shaders)";
        return false;
    }
    if (!compileShader(g, GL_COMPUTE_SHADER, source.c_str(), &resetShader, error))
    {
        if (error) *error = "reset compile: " + *error;
        return false;
    }
    if (!linkComputeProgram(g, resetShader, &_resetProgram, error))
    {
        if (error && error->empty()) *error = "reset program link failed (no log)";
        return false;
    }

    if (!loadFile(resolveShaderPath("cull.comp.glsl"), &source))
    {
        if (error) *error = "cull shader not found (looked next to the executable and in ./shaders)";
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

    if (!loadFile(resolveShaderPath("instance.vert.glsl"), &source)) { if (error) *error = "vert shader not found"; return false; }
    if (!compileShader(g, GL_VERTEX_SHADER, source.c_str(), &vertShader, error))
    { if (error) *error = "vert compile: " + *error; return false; }
    if (!loadFile(resolveShaderPath("instance.frag.glsl"), &source)) { if (error) *error = "frag shader not found"; return false; }
    if (!compileShader(g, GL_FRAGMENT_SHADER, source.c_str(), &fragShader, error))
    { if (error) *error = "frag compile: " + *error; return false; }
    if (!linkProgram(g, vertShader, fragShader, &_drawProgram, error))
    { if (error) *error = "draw link: " + *error; return false; }

    if (!loadFile(resolveShaderPath("pick.frag.glsl"), &source)) { if (error) *error = "pick shader not found"; return false; }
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

    _ringCounts.assign(std::max<size_t>(1, _buffers.geometryCount), 0);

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
    g->glDeleteProgram(_resetProgram);
    g->glDeleteProgram(_cullProgram);
    g->glDeleteProgram(_drawProgram);
    g->glDeleteProgram(_pickProgram);
    _buffers.destroy(g);
    _initialized = false;
}

void Pipeline::resetSlot(osg::GLExtensions* g, unsigned int countBuffer, unsigned int commandBuffer)
{
    g->glUseProgram(_resetProgram);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, commandBuffer);
    // One thread per geometry: the count array and the command array have the
    // same element count, so a single dispatch covers both.
    const uint32_t groups = (static_cast<uint32_t>(_buffers.geometryCount) + 63) / 64;
    if (groups > 0) g->glDispatchCompute(groups, 1, 1);
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

void Pipeline::cull(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const std::vector<uint8_t>& tileActivation,
                    unsigned int countBuffer, unsigned int commandBuffer)
{
    g->glUseProgram(_cullProgram);

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, commandBuffer);

    if (_uViewProjCull >= 0) g->glUniformMatrix4fv(_uViewProjCull, 1, GL_FALSE, viewProj);
    if (_uFrustum >= 0) g->glUniform4fv(_uFrustum, 6, frustum);
    if (_uDisableFrustum >= 0) g->glUniform1ui(_uDisableFrustum, _frustumCulling ? 0u : 1u);

    const uint32_t activeTiles = static_cast<uint32_t>(tileActivation.size());
    if (_uActiveTiles >= 0) g->glUniform1ui(_uActiveTiles, activeTiles);
    if (_uTileActivation >= 0 && !tileActivation.empty())
    {
        // The staging array lives on the pipeline so the frame loop does not
        // hit the allocator 100 times per second.
        _tileUniform.assign(256, 0);
        std::copy(tileActivation.begin(),
                  tileActivation.begin() + std::min<size_t>(256, tileActivation.size()),
                  _tileUniform.begin());
        g->glUniform1uiv(_uTileActivation, 256, _tileUniform.data());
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

    const int slot = _ringSlot;

    const auto t0 = std::chrono::high_resolution_clock::now();
    resetSlot(g, _buffers.countSsbo[slot], _buffers.commandSsbo[slot]);
    const auto t1 = std::chrono::high_resolution_clock::now();
    cull(g, viewProj, frustum, tileActivation, _buffers.countSsbo[slot], _buffers.commandSsbo[slot]);
    const auto t2 = std::chrono::high_resolution_clock::now();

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

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);

    g->glBindVertexArray(_buffers.vao);
    // Critical: indirect commands come from GL_DRAW_INDIRECT_BUFFER, not SSBO.
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
    g->glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                                   static_cast<GLsizei>(_buffers.geometryCount),
                                   static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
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

    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.geometrySsbo);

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
    _tileActivation.assign(maxTile + 1, 0);
    _tileOrder.resize(maxTile + 1);
    _tileInstanceCount.assign(maxTile + 1, 0);
    for (uint32_t t = 0; t <= maxTile; ++t) _tileOrder[t] = t;
    // Precompute per-tile counts once: update() is then O(tiles) instead of O(N).
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t tile = instances[i].tileId;
        if (tile <= maxTile) ++_tileInstanceCount[tile];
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
