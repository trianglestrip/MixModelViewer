// Orbit camera for the viewers (fvm_viewer, fbx_direct).
//
// Math primitives (projection, look-at, frustum planes, box-fit, pick
// unprojection) live in viewer_math.h / viewer_math.cpp; this header keeps
// only the camera state machine that glues them together.
#pragma once

#include "viewer_math.h"

#include <glm/gtc/quaternion.hpp>

#include <algorithm>
#include <cmath>

namespace viewer {

using glm::mat4;
using glm::vec3;

// Orbit camera state shared by both viewers.
//
// The look target (`focus`) and the orbit centre (`pivot`) are independent:
// a left-click sets `pivot` to the picked point WITHOUT touching eye, focus
// or view direction, so the image never changes on click. Orbit drags then
// rotate the camera rigidly around `pivot` (Navisworks focus-on-pick), while
// pan and cursor zoom carry `pivot` along with the scene.
struct OrbitCamera
{
    vec3 focus{0.0f, 0.0f, 0.0f};
    vec3 pivot{0.0f, 0.0f, 0.0f};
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
    // cursor feel that felt inverted in practice. The camera rotates rigidly
    // around `pivot` (the picked point; equals `focus` until the first pick):
    // both the eye and the look target rotate around it, so the image swings
    // around the picked element exactly like Navisworks. Yaw/pitch are
    // re-derived from the rotated direction, which keeps the turntable
    // parameterisation consistent (asin covers the full [-pi/2, pi/2]).
    void orbit(float dxPixels, float dyPixels)
    {
        const float dyaw = dxPixels * 0.006f;
        const float dpitch = -dyPixels * 0.006f;
        // Turntable: yaw about world up, then pitch about the camera's right
        // axis after the yaw. The world-Z angle is -dyaw because the camera
        // yaw parameter increases counter-clockwise seen from above while a
        // right-hand rotation about +Z turns the other way. With this sign
        // and pivot == focus the result is bit-equal to the old additive
        // yaw/pitch update.
        const glm::quat qyaw = glm::angleAxis(-dyaw, vec3(0.0f, 0.0f, 1.0f));
        // The (yaw, pitch) parameterisation stores the camera OFFSET
        // direction eye-focus, not the view direction focus-eye. Rebuilding
        // the angles from forward() would invert pitch and shift yaw by pi
        // every event - the camera alternates between opposite sides of the
        // model ("view flickers while dragging").
        const vec3 dir = glm::normalize(eye() - focus);
        vec3 rightAxis = glm::cross(qyaw * dir, vec3(0.0f, 0.0f, 1.0f));
        float rightLen = glm::length(rightAxis);
        if (rightLen <= 1e-6f)
        {
            // Near the pole cross(offset, up) vanishes. The stable limit is the
            // azimuthal right vector of the current yaw - using it keeps the
            // pitch rotation continuous instead of dropping it (which made the
            // camera jump up/down around vertical).
            rightAxis = vec3(std::cos(yaw), -std::sin(yaw), 0.0f);
            rightLen = 1.0f;
        }
        const glm::quat q = glm::angleAxis(dpitch, rightAxis / rightLen) * qyaw;
        const vec3 dirNew = glm::normalize(q * dir);
        // Clamp pitch to avoid pole singularity/gimbal jump.
        constexpr float kMaxPitch = 89.0f * 3.14159265358979323846f / 180.0f;
        const float rawPitch = std::asin(std::max(-1.0f, std::min(1.0f, dirNew.z)));
        const bool pitchClamped = std::fabs(rawPitch) > kMaxPitch;
        const float newPitch = std::max(-kMaxPitch, std::min(kMaxPitch, rawPitch));
        // At the clamp, atan2(x, y) is ill-conditioned (both -> 0) and yaw spins:
        // keep the previous yaw so the orbit stops smoothly at the pole.
        const float newYaw = pitchClamped ? yaw : std::atan2(dirNew.x, dirNew.y);
        // Rotate the orbit centre by exactly the rotation the CLAMPED angles
        // represent. At the clamp that is zero, so the camera freezes instead
        // of drifting around the pole while the view direction is pinned -
        // that drift was the visible up/down jump. No re-projection of focus:
        // rotating around pivot preserves |focus - pivot| by construction
        // (the old code teleported focus along the view direction).
        const glm::quat qApplied = pitchClamped
            ? glm::angleAxis(newPitch - pitch, rightAxis / rightLen)
            : q;
        focus = pivot + qApplied * (focus - pivot);
        pitch = newPitch;
        yaw = newYaw;
    }

    // Multiplicative zoom; the caller clamps distance to its scene radius.
    void zoom(float factor) { distance *= factor; }

    // Zoom toward the cursor (Navisworks-style): the world point under the
    // cursor on the focus plane (the plane through `focus` perpendicular to
    // the view direction) stays fixed on screen. Eye and focus both move
    // toward that point by `factor`, so the view direction (yaw/pitch) never
    // changes and the image cannot jump. ndcX/ndcY are in [-1,1] with the
    // same top-left-origin convention the pick path uses (y already flipped).
    void zoomAt(float factor, float ndcX, float ndcY, float aspect, float fovYRadians)
    {
        factor = std::max(0.05f, std::min(20.0f, factor));
        const vec3 f = forward();
        const float tanV = std::tan(fovYRadians * 0.5f);
        const vec3 dir = glm::normalize(
            f + right() * (ndcX * tanV * aspect) + up() * (ndcY * tanV));
        const float denom = glm::dot(dir, f);
        // Ray nearly parallel to the focus plane: no stable cursor point,
        // fall back to a centred zoom.
        if (denom < 1e-4f)
        {
            zoom(factor);
            return;
        }
        const vec3 p = eye() + dir * (distance / denom);
        focus = p + (focus - p) * factor;
        // The picked orbit centre is a world point: carry it through the same
        // similarity transform so zooming does not slide it relative to the
        // scene.
        pivot = p + (pivot - p) * factor;
        distance *= factor;
    }

    // Set the orbit centre to a picked world-space point WITHOUT touching
    // the camera: eye, look target and view direction all stay exactly where
    // they are, so the click never changes the image. Only the centre that
    // future orbit/zoom/pan operations use changes (Navisworks
    // focus-on-pick). A miss leaves the current centre untouched.
    void setPivot(const vec3& p) { pivot = p; }

    // Camera basis vectors (world-up constrained, consistent with eye()).
    vec3 forward() const { return glm::normalize(focus - eye()); }
    vec3 right() const { return glm::normalize(glm::cross(forward(), vec3(0.0f, 0.0f, 1.0f))); }
    vec3 up() const { return glm::cross(right(), forward()); }

    // Screen-space pan (middle-button drag). dx/dy are pixel deltas in OSG's
    // y-up coordinates; the scene follows the cursor. The world-per-pixel
    // scale is measured at the focus plane so 1 pixel of drag moves exactly
    // 1 pixel worth of scene - the pan speed scales with zoom distance.
    // Moving focus shifts eye() too (it is focus + orbit offset), so focus
    // stays the pivot the model orbits around. The picked orbit centre
    // travels with the scene so the next orbit still spins around the same
    // element.
    void pan(float dxPixels, float dyPixels, float viewportHeight, float fovYRadians)
    {
        const float worldPerPixel = 2.0f * distance * std::tan(fovYRadians * 0.5f) /
                                    std::max(viewportHeight, 1.0f);
        const vec3 delta = (right() * dxPixels + up() * dyPixels) * worldPerPixel;
        focus -= delta;
        pivot -= delta;
    }
};

} // namespace viewer
