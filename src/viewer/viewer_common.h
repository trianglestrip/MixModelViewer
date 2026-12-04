// Shared math / context helpers for the viewers (fvm_viewer, fbx_direct).
//
// The matrix math used to be hand-rolled per executable; it now goes through
// glm so the two viewers cannot drift apart. The conventions are unchanged
// and verified equivalent to the previous hand-written code:
//   - column-major storage, flattened with value_ptr for glUniformMatrix4fv
//   - glm::perspectiveZO == the old D3D-style depth-range [0,1] projection
//   - glm::lookAtRH == the old cross(f, up) basis construction
// Frustum-plane extraction has no glm counterpart and stays hand-written.
#pragma once

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>

namespace viewer {

using glm::mat4;
using glm::vec3;
using glm::vec4;

// D3D-style projection (depth range [0, 1]), matching the hand-written
// perspective() it replaces and the depth semantics of the cull shaders.
inline mat4 perspectiveZO(float fovyRadians, float aspect, float nearZ, float farZ)
{
    return glm::perspectiveZO(fovyRadians, aspect, nearZ, farZ);
}

// Right-handed look-at, matching the old lookAt() basis construction.
inline mat4 lookAtRH(const vec3& eye, const vec3& center, const vec3& up)
{
    return glm::lookAtRH(eye, center, up);
}

// Column-major flatten for glUniformMatrix4fv into the float[16] the
// pipeline/pick interfaces still take.
inline void flatten(const mat4& m, float out[16])
{
    const float* p = glm::value_ptr(m);
    std::copy(p, p + 16, out);
}

// Gribb-Hartmann plane extraction from a column-major clip matrix.
inline void buildFrustum(const mat4& m, float out[24])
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

// Orbit camera state shared by both viewers.
struct OrbitCamera
{
    vec3 focus{0.0f, 0.0f, 0.0f};
    float yaw = 0.0f;
    float pitch = 0.35f;
    float distance = 10.0f;

    vec3 eye() const
    {
        return focus + distance * vec3(
            std::cos(pitch) * std::sin(yaw),
            std::cos(pitch) * std::cos(yaw),
            std::sin(pitch));
    }

    // Drag-the-camera turntable (Navisworks feel): dragging right turns the
    // camera right (scene flows left), dragging up tilts the camera down.
    // User-verified sign convention; flipped once from the content-follows
    // cursor feel that felt inverted in practice.
    void orbit(float dxPixels, float dyPixels)
    {
        yaw += dxPixels * 0.006f;
        pitch = std::max(-1.5f, std::min(1.5f, pitch - dyPixels * 0.006f));
    }

    // Multiplicative zoom; the caller clamps distance to its scene radius.
    void zoom(float factor) { distance *= factor; }

    // Re-seat the orbit pivot on a picked world-space point without moving
    // the eye: distance/yaw/pitch are re-derived so eye() is unchanged and
    // the view does not jump, but subsequent orbit/zoom rotate around the
    // picked point (Navisworks-style focus-on-pick). Pitch keeps the same
    // +-1.5 clamp as orbit(); only extreme near-vertical views deform.
    void setPivot(const vec3& p)
    {
        const vec3 d = eye() - p;
        const float len = std::max(glm::length(d), 1e-5f);
        const vec3 dir = d / len;
        distance = len;
        pitch = std::max(-1.5f, std::min(1.5f, std::asin(dir.z)));
        yaw = std::atan2(dir.x, dir.y);
        focus = p;
    }

    // Camera basis vectors (world-up constrained, consistent with eye()).
    vec3 forward() const { return glm::normalize(focus - eye()); }
    vec3 right() const { return glm::normalize(glm::cross(forward(), vec3(0.0f, 0.0f, 1.0f))); }
    vec3 up() const { return glm::cross(right(), forward()); }

    // Screen-space pan (middle-button drag). dx/dy are pixel deltas in OSG's
    // y-up coordinates; the scene follows the cursor. The world-per-pixel
    // scale is measured at the focus plane so 1 pixel of drag moves exactly
    // 1 pixel worth of scene - the pan speed scales with zoom distance.
    // Moving focus shifts eye() too (it is focus + orbit offset), so focus
    // stays the pivot the model orbits around.
    void pan(float dxPixels, float dyPixels, float viewportHeight, float fovYRadians)
    {
        const float worldPerPixel = 2.0f * distance * std::tan(fovYRadians * 0.5f) /
                                    std::max(viewportHeight, 1.0f);
        focus -= (right() * dxPixels + up() * dyPixels) * worldPerPixel;
    }
};

} // namespace viewer
