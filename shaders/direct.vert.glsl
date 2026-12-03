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

void main()
{
    gl_Position = uViewProj * vec4(aPos, 1.0);
    vNormal = aNormal;
    vWorldPos = aPos;
    // Kept so the shared instance.frag.glsl can be used unchanged; the
    // baseline disables selection by setting uSelectedId to 0xffffffff.
    vInstanceId = uint(gl_BaseInstance);
}
