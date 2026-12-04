// Orbit camera for the viewers (fvm_viewer, fbx_direct).
//
// Math primitives (projection, look-at, frustum planes, box-fit, pick
// unprojection) live in viewer_math.h / viewer_math.cpp; this header keeps
// only the camera state machine that glues them together.
#pragma once

#include "viewer_math.h"

#include <algorithm>
#include <cmath>

namespace viewer {

using glm::mat4;
using glm::vec3;
using glm::vec4;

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
