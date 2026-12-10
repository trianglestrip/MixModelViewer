#version 460 core

// Baseline vertex stage for fbx_direct (the "FBX as loaded" comparison path).
//
// Deliberately naive, mirroring what a minimal FBX viewer does: vertex data
// is float32 world-space baked at load time, position + normal interleaved
// (24 B/vertex), no quantization, no instancing, no compact lists. One draw
// command per baked mesh node, submitted through a single
// glMultiDrawArraysIndirect call.

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
// Per-corner base color baked from the face material (authored sRGB floats,
// same convention the converter packs into triColors; converted below).
layout(location = 2) in vec4 aColor;
// Per-face PBR parameters baked from the face material.
layout(location = 3) in float aRoughness;
layout(location = 4) in float aMetalness;

uniform mat4 uViewProj;

vec3 srgbToLinear(vec3 c)
{
    bvec3 cutoff = lessThanEqual(c, vec3(0.04045));
    vec3 lower = c / 12.92;
    vec3 higher = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(higher, lower, vec3(cutoff));
}

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;
// The shared instance.frag.glsl declares a flat vColor input (per-instance
// base color on the GPU-driven path). The baseline feeds it the baked
// per-face material color (flat interpolation: one color per triangle),
// falling back to a neutral tint for vertices without material data.
flat out vec4 vColor;
// Remaining inputs of the shared instance.frag.glsl (texture/tri-color/TAA
// rounds): the baseline carries none of that data, so feed neutral values
// (no texture, no per-face color, zero velocity via vPrevClip == vClip).
flat out uint vTriColorFirst;
flat out uint vTriColorCount;
flat out float vRoughness;
flat out float vMetalness;
out vec2 vUv;
flat out uint vTextureId;
flat out uint vTexturePool;
out vec4 vClip;
out vec4 vPrevClip;

void main()
{
    gl_Position = uViewProj * vec4(aPos, 1.0);
    vNormal = aNormal;
    vWorldPos = aPos;
    vColor = vec4(srgbToLinear(aColor.rgb), aColor.a);
    // Kept so the shared instance.frag.glsl can be used unchanged; the
    // baseline disables selection by setting uSelectedId to 0xffffffff.
    vInstanceId = uint(gl_BaseInstance);
    vTriColorFirst = 0u;
    vTriColorCount = 0u;
    vRoughness = aRoughness;
    vMetalness = aMetalness;
    vUv = vec2(0.0);
    vTextureId = 0u;
    vTexturePool = 0u;
    vClip = gl_Position;
    vPrevClip = gl_Position;
}
