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

uniform mat4 uViewProj;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;
// The shared instance.frag.glsl declares a flat vColor input (per-instance
// base color on the GPU-driven path). The baseline path carries no material
// data, so it feeds the same neutral default the FVM path uses when a file
// has no color section - without this the program fails to link with
// "vColor not declared as input from previous stage".
flat out vec4 vColor;
// Remaining inputs of the shared instance.frag.glsl (texture/tri-color/TAA
// rounds): the baseline carries none of that data, so feed neutral values
// (no texture, no per-face color, zero velocity via vPrevClip == vClip).
flat out uint vTriColorFirst;
flat out uint vTriColorCount;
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
    vColor = vec4(0.62, 0.70, 0.80, 1.0);
    // Kept so the shared instance.frag.glsl can be used unchanged; the
    // baseline disables selection by setting uSelectedId to 0xffffffff.
    vInstanceId = uint(gl_BaseInstance);
    vTriColorFirst = 0u;
    vTriColorCount = 0u;
    vUv = vec2(0.0);
    vTextureId = 0u;
    vTexturePool = 0u;
    vClip = gl_Position;
    vPrevClip = gl_Position;
}
