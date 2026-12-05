// Math utilities for the viewers, split out of viewer_common.h / main.cpp so
// geometry helpers live in their own translation unit instead of being
// recompiled (or copy-pasted) wherever a viewer needs them.
//
// Everything routes through glm for the primitive operations (projection,
// look-at, value_ptr) and keeps hand-written code only where glm has no
// counterpart (Gribb-Hartmann frustum planes, box-fit framing, the pick
// unprojection whose pixel conventions are tied to makePickViewProj).
#pragma once

#include <glm/glm.hpp>

namespace viewer {

using glm::mat4;
using glm::vec3;

// D3D-style projection (depth range [0, 1]), matching the cull shaders'
// depth semantics.
mat4 perspectiveZO(float fovyRadians, float aspect, float nearZ, float farZ);

// Right-handed look-at.
mat4 lookAtRH(const vec3& eye, const vec3& center, const vec3& up);

// Column-major flatten for glUniformMatrix4fv into a float[16].
void flatten(const mat4& m, float out[16]);

// Gribb-Hartmann plane extraction from a column-major clip matrix; no glm
// counterpart. out receives 6 planes x 4 components (a, b, c, d), normalized.
void buildFrustum(const mat4& m, float out[24]);

// Box-fit framing distance: every world-up (z) extent is constrained by the
// vertical FOV, the two ground axes by the horizontal FOV; the tilt factor
// 1/cos(pitch) keeps far corners inside the frustum and 1.1 adds margin.
// Takes raw min/max arrays so callers can pass any bounds (header, pick,
// selection) without a format dependency.
float fitViewDistance(const float boundsMin[3], const float boundsMax[3],
                      float width, float height,
                      float fovYRadians, float pitchRadians);

// Unproject a picked pixel to world space using the pick pass conventions
// (makePickViewProj): cursor y is top-left origin, the ray goes through the
// pixel CENTER (+0.5), and the window depth (z_ndc + 1) / 2 is linearized
// before the inverse transform. Returns false when depth is 1.0 (background)
// or the homogeneous divide degenerates.
// Cursor pixel -> NDC. The cursor arrives with a top-left origin (the
// viewer's event convention) and the ray goes through the pixel centre, so
// both the pick pass and cursor-anchored zoom share this one conversion.
void cursorNdc(int px, int py, int width, int height, float* ndcX, float* ndcY);

bool unprojectPickPixel(float depth, int px, int py,
                        int width, int height, const mat4& viewProj,
                        vec3* outWorld);

} // namespace viewer
