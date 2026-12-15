#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"
#include "pipeline_internal.h"

#include "env_map.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace gpu {

namespace {

constexpr int kEnvEquirectWidth = 1024;
constexpr int kEnvEquirectHeight = 512;

} // namespace

void Pipeline::destroyEnvironment(osg::GLExtensions* g)
{
    (void)g;
    auto delTex = [](unsigned int& t) {
        if (t)
        {
            makeTextureNonResidentIfSupported(t);
            ::glDeleteTextures(1, &t);
            t = 0;
        }
    };
    delTex(_envEquirectTex);
    delTex(_envSpecCube);
    delTex(_envBrdfLut);
    _envActive = false;
    _envName = "none";
    if (_shComputed) std::memcpy(_sh, _shSky, sizeof(_sh));
}

bool Pipeline::setEnvironment(osg::GLExtensions* g, const std::string& name, std::string* error)
{
    if (!g || !_initialized)
    {
        if (error) *error = "pipeline is not initialized";
        return false;
    }
    if (name.empty() || name == "none")
    {
        destroyEnvironment(g);
        return true;
    }

    EnvImage image;
    if (isEnvPreset(name))
    {
        if (!generateEnvPreset(name, kEnvEquirectWidth, kEnvEquirectHeight, &image))
        {
            if (error) *error = "failed to generate environment preset '" + name + "'";
            return false;
        }
    }
    else if (!loadEnvHdr(name, &image))
    {
        if (error) *error = "cannot load environment '" + name +
                            "' (expected a preset name or an equirectangular Radiance .hdr)";
        return false;
    }

    const SharedPrograms& s = sharedPrograms();
    if (!s.envPrefilter || !s.envBrdf || !s.envBackground)
    {
        if (error) *error = "environment shader programs are not available";
        return false;
    }

    destroyEnvironment(g);

    // --- Equirectangular source (background + prefilter source) ----------
    ::glGenTextures(1, &_envEquirectTex);
    ::glBindTexture(GL_TEXTURE_2D, _envEquirectTex);
    ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB16F, image.width, image.height, 0,
                   GL_RGB, GL_FLOAT, image.rgb.data());
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    // Wrap in longitude so the atan seam is continuous, clamp in latitude.
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    ::glBindTexture(GL_TEXTURE_2D, 0);

    // --- Prefiltered specular cubemap ------------------------------------
    _envCubeSize = 128;
    _envCubeMips = 6; // 128, 64, 32, 16, 8, 4
    ::glGenTextures(1, &_envSpecCube);
    ::glBindTexture(GL_TEXTURE_CUBE_MAP, _envSpecCube);
    for (int level = 0; level < _envCubeMips; ++level)
    {
        const int size = std::max(1, _envCubeSize >> level);
        for (int face = 0; face < 6; ++face)
            ::glTexImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + face, level, GL_RGBA16F,
                           size, size, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
    }
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_WRAP_R, GL_CLAMP_TO_EDGE);
    ::glTexParameteri(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_MAX_LEVEL, _envCubeMips - 1);
    ::glBindTexture(GL_TEXTURE_CUBE_MAP, 0);

    g->glUseProgram(s.envPrefilter);
    g->glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, _envEquirectTex);
    if (s.uEnvPrefilterEnv >= 0) g->glUniform1i(s.uEnvPrefilterEnv, 0);
    for (int level = 0; level < _envCubeMips; ++level)
    {
        const int size = std::max(1, _envCubeSize >> level);
        const float roughness = _envCubeMips > 1
            ? static_cast<float>(level) / static_cast<float>(_envCubeMips - 1) : 0.0f;
        if (s.uEnvPrefilterRoughness >= 0) g->glUniform1f(s.uEnvPrefilterRoughness, roughness);
        if (s.uEnvPrefilterSize >= 0) g->glUniform1i(s.uEnvPrefilterSize, size);
        for (int face = 0; face < 6; ++face)
        {
            g->glBindImageTexture(0, _envSpecCube, level, GL_FALSE, face,
                                  GL_WRITE_ONLY, GL_RGBA16F);
            if (s.uEnvPrefilterFace >= 0) g->glUniform1i(s.uEnvPrefilterFace, face);
            g->glDispatchCompute(static_cast<GLuint>((size + 7) / 8),
                                 static_cast<GLuint>((size + 7) / 8), 1);
            g->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        }
    }
    g->glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA16F);
    ::glBindTexture(GL_TEXTURE_2D, 0);

    // --- BRDF split-sum LUT (created once per process/pipeline) ----------
    if (_envBrdfLut == 0)
    {
        ::glGenTextures(1, &_envBrdfLut);
        ::glBindTexture(GL_TEXTURE_2D, _envBrdfLut);
        ::glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, 128, 128, 0, GL_RG, GL_HALF_FLOAT, nullptr);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        ::glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        ::glBindTexture(GL_TEXTURE_2D, 0);
        g->glUseProgram(s.envBrdf);
        g->glBindImageTexture(0, _envBrdfLut, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RG16F);
        if (s.uEnvBrdfSize >= 0) g->glUniform1i(s.uEnvBrdfSize, 128);
        g->glDispatchCompute(16, 16, 1);
        g->glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
        g->glBindImageTexture(0, 0, 0, GL_FALSE, 0, GL_READ_WRITE, GL_RGBA16F);
    }

    // --- Diffuse irradiance SH -------------------------------------------
    projectEnvSh(image, _envSh);
    std::memcpy(_sh, _envSh, sizeof(_sh));
    _envActive = true;
    _envName = name;
    return true;
}

void Pipeline::renderEnvironmentBackground(osg::GLExtensions* g, const float viewProj[16],
                                           const float prevViewProj[16],
                                           const float cameraPos[3])
{
    if (!_envActive || !_envBackground || _envEquirectTex == 0 || !_initialized) return;
    const SharedPrograms& s = sharedPrograms();
    if (!s.envBackground) return;

    // Inverse view-projection on the CPU (column-major floats -> glm).
    glm::mat4 vp(1.0f);
    std::memcpy(glm::value_ptr(vp), viewProj, sizeof(float) * 16);
    const glm::mat4 invVp = glm::inverse(vp);

    g->glUseProgram(s.envBackground);
    g->glActiveTexture(GL_TEXTURE0);
    ::glBindTexture(GL_TEXTURE_2D, _envEquirectTex);
    if (s.uEnvBgEnv >= 0) g->glUniform1i(s.uEnvBgEnv, 0);
    if (s.uEnvBgInvViewProj >= 0)
        g->glUniformMatrix4fv(s.uEnvBgInvViewProj, 1, GL_FALSE, glm::value_ptr(invVp));
    if (s.uEnvBgViewProj >= 0)
        g->glUniformMatrix4fv(s.uEnvBgViewProj, 1, GL_FALSE, viewProj);
    if (s.uEnvBgPrevViewProj >= 0)
        g->glUniformMatrix4fv(s.uEnvBgPrevViewProj, 1, GL_FALSE, prevViewProj);
    if (s.uEnvBgCameraPos >= 0) g->glUniform3fv(s.uEnvBgCameraPos, 1, cameraPos);
    if (s.uEnvBgIntensity >= 0) g->glUniform1f(s.uEnvBgIntensity, _envIntensity);
    const bool mrt = _mrtEnabled && _offscreenTargets && _rt.valid();
    if (s.uEnvBgHasVelocity >= 0) g->glUniform1i(s.uEnvBgHasVelocity, mrt ? 1 : 0);

    // Depth == 1.0 is exactly the untouched background; geometry keeps its
    // fragments and the depth buffer (Hi-Z / SSAO / hashes) is not modified.
    GLint savedFunc = GL_LESS;
    ::glGetIntegerv(GL_DEPTH_FUNC, &savedFunc);
    GLboolean depthMask = GL_TRUE;
    ::glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_EQUAL);
    ::glDepthMask(GL_FALSE);
    ::glDisable(GL_BLEND);
    if (_emptyVao == 0) g->glGenVertexArrays(1, &_emptyVao);
    g->glBindVertexArray(_emptyVao);
    ::glDrawArrays(GL_TRIANGLES, 0, 3);
    g->glBindVertexArray(0);
    ::glDepthFunc(static_cast<GLenum>(savedFunc));
    ::glDepthMask(depthMask ? GL_TRUE : GL_FALSE);
    ::glBindTexture(GL_TEXTURE_2D, 0);
}

} // namespace gpu
