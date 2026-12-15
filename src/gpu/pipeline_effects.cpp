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

#include "pipeline_internal.h"

namespace gpu {

void Pipeline::destroyHiZ(osg::GLExtensions* g)
{
    if (_depthFbo && g->glDeleteFramebuffers)
        g->glDeleteFramebuffers(1, &_depthFbo);
    _depthFbo = 0;
    if (_depthTex)
    {
        makeTextureNonResidentIfSupported(_depthTex);
        ::glDeleteTextures(1, &_depthTex);
    }
    _depthTex = 0;
    for (unsigned int& tex : _hizTex)
    {
        if (tex)
        {
            makeTextureNonResidentIfSupported(tex);
            ::glDeleteTextures(1, &tex);
        }
        tex = 0;
    }
    _hizLevels = 0;
    _hizW = _hizH = 0;
    _depthW = _depthH = 0;
    _hizReady = false;
    _hizBuildEyeValid = false;
    _hizDirty = false;
    // SSAO shares this teardown path: both effects consume the depth copy.
    if (_ssaoTex)
    {
        makeTextureNonResidentIfSupported(_ssaoTex);
        ::glDeleteTextures(1, &_ssaoTex);
    }
    _ssaoTex = 0;
    if (_ssaoFinalTex)
    {
        makeTextureNonResidentIfSupported(_ssaoFinalTex);
        ::glDeleteTextures(1, &_ssaoFinalTex);
    }
    _ssaoFinalTex = 0;
    _ssaoW = _ssaoH = 0;
    if (_emptyVao) g->glDeleteVertexArrays(1, &_emptyVao);
    _emptyVao = 0;
}

bool Pipeline::ensureRenderTargets(osg::GLExtensions* g, int width, int height)
{
    if (!g || width <= 0 || height <= 0) return false;
    // Shadow map first: it is window-size independent, so it must be created
    // even when the color/depth targets already match and we return early.
    if (_rt.shadowFbo == 0)
    {
        ::glGenTextures(1, &_rt.shadowTex);
        ::glBindTexture(GL_TEXTURE_2D, _rt.shadowTex);
        ::glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24,
                       RenderTargets::kShadowSize, RenderTargets::kShadowSize, 0,
                       GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        // Outside the light frustum the map reads as "far" (white border), so
        // fragments beyond it stay lit instead of being shadowed.
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_BORDER);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_BORDER);
        const float border[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        ::glTexParameterfv(GL_TEXTURE_2D, GL_TEXTURE_BORDER_COLOR, border);
        ::glBindTexture(GL_TEXTURE_2D, 0);
        g->glGenFramebuffers(1, &_rt.shadowFbo);
        g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.shadowFbo);
        g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT,
                                 GL_TEXTURE_2D, _rt.shadowTex, 0);
        ::glDrawBuffer(GL_NONE);
        ::glReadBuffer(GL_NONE);
        if (g->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        {
            g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
            g->glDeleteFramebuffers(1, &_rt.shadowFbo);
            ::glDeleteTextures(1, &_rt.shadowTex);
            _rt.shadowFbo = 0;
            _rt.shadowTex = 0;
        }
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    }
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

    // OIT accumulation targets (transparent pass), only when the opt-in path
    // is enabled: two full-size float targets otherwise sit unused.
    // The depth attachment is the shared scene depth texture, so no depth copy
    // is needed.
    if (_oitEnabled)
    {
    ::glGenTextures(1, &_rt.oitAccumTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.oitAccumTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, width, height, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    ::glGenTextures(1, &_rt.oitRevealTex);
    ::glBindTexture(GL_TEXTURE_2D, _rt.oitRevealTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, width, height, 0, GL_RED, GL_HALF_FLOAT, nullptr);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    g->glGenFramebuffers(1, &_rt.oitFbo);
    g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.oitFbo);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, _rt.oitAccumTex, 0);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, _rt.oitRevealTex, 0);
    const GLenum oitBufs[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    g->glDrawBuffers(2, oitBufs);
    if (g->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        destroyRenderTargets(g);
        return false;
    }

    // The OIT FBO shares the scene depth texture (created above).
    g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.oitFbo);
    g->glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, _rt.depthTex, 0);
    if (g->glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
    {
        g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
        destroyRenderTargets(g);
        return false;
    }
    } // _oitEnabled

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
    if (_rt.oitFbo && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.oitFbo);
    _rt.oitFbo = 0;
    // Shadow-map target (window-size independent): release it with the others
    // or every model load leaks a 2048^2 depth texture + FBO.
    if (_rt.shadowFbo && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.shadowFbo);
    _rt.shadowFbo = 0;
    if (_rt.depthFbo && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.depthFbo);
    for (int i=0;i<2;++i) { if (_rt.historyFbo[i] && g && g->glDeleteFramebuffers) g->glDeleteFramebuffers(1, &_rt.historyFbo[i]); _rt.historyFbo[i]=0; }
    auto delTex = [&](unsigned int& t){ if (t) { makeTextureNonResidentIfSupported(t); ::glDeleteTextures(1, &t); t = 0; } };
    delTex(_rt.colorTex); delTex(_rt.depthTex); delTex(_rt.normalTex); delTex(_rt.velocityTex);
    delTex(_rt.shadowTex);
    delTex(_rt.oitAccumTex); delTex(_rt.oitRevealTex);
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
        if (_depthTex)
        {
            makeTextureNonResidentIfSupported(_depthTex);
            ::glDeleteTextures(1, &_depthTex);
        }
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
            if (_depthTex)
            {
                makeTextureNonResidentIfSupported(_depthTex);
                ::glDeleteTextures(1, &_depthTex);
            }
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
        if (_ssaoFinalTex) ::glDeleteTextures(1, &_ssaoFinalTex);
        ::glGenTextures(1, &_ssaoTex);
        ::glBindTexture(GL_TEXTURE_2D, _ssaoTex);
        g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, width, height);
        // Linear filtering hides the 8x8 compute tiles and the 8-tap pattern.
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        ::glGenTextures(1, &_ssaoFinalTex);
        ::glBindTexture(GL_TEXTURE_2D, _ssaoFinalTex);
        g->glTexStorage2D(GL_TEXTURE_2D, 1, GL_R8, width, height);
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
    if (s.uSsaoIntensity >= 0) g->glUniform1f(s.uSsaoIntensity, _ssaoIntensity);
    // focal = viewportHeight / (2 tan(fov/2)); for a ZO perspective matrix
    // m[5] = 1/tan(fov/2), so focal = 0.5 * height * m[5].
    if (s.uSsaoPixelScale >= 0)
        g->glUniform1f(s.uSsaoPixelScale, 0.5f * static_cast<float>(height) * viewProj[5]);
    if (s.uSsaoSlices >= 0) g->glUniform1i(s.uSsaoSlices, _ssaoSlices);
    if (s.uSsaoSteps >= 0) g->glUniform1i(s.uSsaoSteps, _ssaoSteps);
    g->glBindImageTexture(0, _ssaoTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
    g->glDispatchCompute((static_cast<GLuint>(width) + 7) / 8,
                         (static_cast<GLuint>(height) + 7) / 8, 1);
    g->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);

    // Denoise: 5x5 depth-aware filter of the GTAO term (XeGTAO's spatial
    // step). Writes the final texture the composite consumes.
    if (s.ssaoDenoise && _ssaoFinalTex)
    {
        g->glUseProgram(s.ssaoDenoise);
        GLuint64 hAo = 0, hDepth = 0;
        using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
        using MakeResidentProc = void (APIENTRY *)(GLuint64);
        using UniformHandleProc = void (APIENTRY *)(GLint, GLuint64);
        static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
        static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
        static auto uniformHandle = reinterpret_cast<UniformHandleProc>(wglGetProcAddress("glUniformHandleui64ARB"));
        if (getTexHandle && makeResident && uniformHandle) {
            hAo = getTexHandle(_ssaoTex); makeResident(hAo);
            hDepth = getTexHandle(_depthTex); makeResident(hDepth);
            if (s.uSsaoDenoiseAo >= 0) uniformHandle(s.uSsaoDenoiseAo, hAo);
            if (s.uSsaoDenoiseDepth >= 0) uniformHandle(s.uSsaoDenoiseDepth, hDepth);
        }
        if (s.uSsaoDenoiseSize >= 0)
            g->glUniform2f(s.uSsaoDenoiseSize, static_cast<float>(width), static_cast<float>(height));
        g->glBindImageTexture(0, _ssaoFinalTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_R8);
        g->glDispatchCompute((static_cast<GLuint>(width) + 7) / 8,
                             (static_cast<GLuint>(height) + 7) / 8, 1);
        g->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    }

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
            GLuint64 h = getTexHandle(_ssaoFinalTex ? _ssaoFinalTex : _ssaoTex);
            makeResident(h); uniformHandle(s.uSsaoAo, h);
        } else {
            g->glActiveTexture(GL_TEXTURE0);
            ::glBindTexture(GL_TEXTURE_2D, _ssaoFinalTex ? _ssaoFinalTex : _ssaoTex);
            if (s.uSsaoAo >= 0) g->glUniform1i(s.uSsaoAo, 0);
        }
    }
    ::glDisable(GL_DEPTH_TEST);
    ::glDepthMask(GL_FALSE);
    ::glEnable(GL_BLEND);
    ::glBlendFunc(GL_DST_COLOR, GL_ZERO);
    // The composite is a single-output multiply: it must not touch the MRT
    // attachments (normal / velocity), whose values would otherwise be
    // undefined and break TAA. Restrict the draw buffers to attachment 0.
    const bool mrtActive = _mrtEnabled && _offscreenTargets;
    if (mrtActive)
    {
        const GLenum only0 = GL_COLOR_ATTACHMENT0;
        g->glDrawBuffers(1, &only0);
    }
    if (_emptyVao == 0) g->glGenVertexArrays(1, &_emptyVao);
    g->glBindVertexArray(_emptyVao);
    ::glDrawArrays(GL_TRIANGLES, 0, 3);
    g->glBindVertexArray(0);
    if (mrtActive)
    {
        const GLenum all3[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
        g->glDrawBuffers(3, all3);
    }
    ::glDisable(GL_BLEND);
    ::glDepthMask(GL_TRUE);
    ::glEnable(GL_DEPTH_TEST);
    ::glBindTexture(GL_TEXTURE_2D, 0);
}

bool Pipeline::readSsaoStats(osg::GLExtensions* g, float* outMin, float* outMean,
                             float* outMax)
{
    (void)g;
    if (!_ssaoFinalTex || _ssaoW <= 0 || _ssaoH <= 0) return false;
    std::vector<uint8_t> pixels(static_cast<size_t>(_ssaoW) * _ssaoH, 0);
    ::glBindTexture(GL_TEXTURE_2D, _ssaoFinalTex);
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
        ++_hizBuildSeq; // a rebuilt pyramid invalidates the cached tile mask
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
    ++_hizBuildSeq;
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





} // namespace gpu
