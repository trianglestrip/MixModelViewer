#include "viewer_math.h"

#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>

namespace viewer {

mat4 perspectiveZO(float fovyRadians, float aspect, float nearZ, float farZ)
{
    return glm::perspectiveZO(fovyRadians, aspect, nearZ, farZ);
}

mat4 lookAtRH(const vec3& eye, const vec3& center, const vec3& up)
{
    return glm::lookAtRH(eye, center, up);
}

void flatten(const mat4& m, float out[16])
{
    const float* p = glm::value_ptr(m);
    std::copy(p, p + 16, out);
}

void buildFrustum(const mat4& m, float out[24])
{
    float cm[16];
    flatten(m, cm);
    const float* p = cm;
    const float planes[6][4] = {
        {p[3] + p[0], p[7] + p[4], p[11] + p[8], p[15] + p[12]}, // left
        {p[3] - p[0], p[7] - p[4], p[11] - p[8], p[15] - p[12]}, // right
        {p[3] + p[1], p[7] + p[5], p[11] + p[9], p[15] + p[13]}, // bottom
        {p[3] - p[1], p[7] - p[5], p[11] - p[9], p[15] - p[13]}, // top
        {p[3] + p[2], p[7] + p[6], p[11] + p[10], p[15] + p[14]}, // near
        {p[3] - p[2], p[7] - p[6], p[11] - p[10], p[15] - p[14]}, // far
    };
    for (int f = 0; f < 6; ++f)
    {
        const float len = std::sqrt(planes[f][0] * planes[f][0] +
                                    planes[f][1] * planes[f][1] +
                                    planes[f][2] * planes[f][2]) + 1e-8f;
        for (int c = 0; c < 4; ++c) out[f * 4 + c] = planes[f][c] / len;
    }
}

float fitViewDistance(const float boundsMin[3], const float boundsMax[3],
                      float width, float height,
                      float fovYRadians, float pitchRadians)
{
    const float ext[3] = {
        boundsMax[0] - boundsMin[0],
        boundsMax[1] - boundsMin[1],
        boundsMax[2] - boundsMin[2],
    };
    if (ext[0] <= 0.0f && ext[1] <= 0.0f && ext[2] <= 0.0f) return 0.0f;
    const float tanV = std::tan(fovYRadians * 0.5f);
    const float tanH = tanV * (width / height);
    float fit = 0.0f;
    for (int a = 0; a < 3; ++a)
    {
        // z is world-up; it is constrained by the vertical FOV, the two
        // ground axes by the (wider) horizontal FOV.
        const float t = (a == 2) ? tanV : tanH;
        fit = std::max(fit, 0.5f * ext[a] / std::max(t, 1e-4f));
    }
    // The orbit eye sits on a tilted direction, so the fit distance grows by
    // 1/cos(pitch) to keep far corners inside the frustum; 1.1 adds margin.
    // The factor diverges at the poles - clamp it, otherwise selecting a
    // model while looking almost straight down throws the camera absurdly far
    // away (a visible jump).
    const float pitchFactor = 1.0f / std::max(std::cos(pitchRadians), 0.2f);
    return fit * pitchFactor * 1.1f;
}

void cursorNdc(int px, int py, int width, int height, float* ndcX, float* ndcY)
{
    const float glY = static_cast<float>(height - 1 - py);
    *ndcX = 2.0f * (static_cast<float>(px) + 0.5f) / static_cast<float>(width) - 1.0f;
    *ndcY = 2.0f * (glY + 0.5f) / static_cast<float>(height) - 1.0f;
}

bool unprojectPickPixel(float depth, int px, int py,
                        int width, int height, const mat4& viewProj,
                        vec3* outWorld)
{
    if (depth >= 1.0f) return false; // background, nothing picked
    // Window depth = (z_ndc + 1) / 2 under the default [0,1] depth range -
    // linearize before unprojecting (raw depth seats the pivot far beyond
    // the real surface).
    float ndcX = 0.0f, ndcY = 0.0f;
    cursorNdc(px, py, width, height, &ndcX, &ndcY);
    const float ndcZ = 2.0f * depth - 1.0f;
    const glm::vec4 hitWorld = glm::inverse(viewProj) *
                               glm::vec4(ndcX, ndcY, ndcZ, 1.0f);
    if (std::fabs(hitWorld.w) <= 1e-8f) return false;
    *outWorld = glm::vec3(hitWorld) / hitWorld.w;
    return true;
}

} // namespace viewer
