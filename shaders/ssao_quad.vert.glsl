#version 460 core

// Fullscreen triangle for the SSAO composite. No vertex attributes: the
// three corners are generated from gl_VertexID, so an empty VAO is enough.
// The oversized triangle avoids the diagonal seam a two-triangle quad can
// show with edge sampling.

out vec2 vUv;

void main()
{
    vec2 p = vec2(
        (gl_VertexID == 1) ? 3.0 : -1.0,
        (gl_VertexID == 2) ? 3.0 : -1.0);
    vUv = p * 0.5 + 0.5;
    gl_Position = vec4(p, 0.0, 1.0);
}
