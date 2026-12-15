#version 460
// Fullscreen triangle at the far plane. The fragment stage samples the
// environment map and writes it where the depth buffer is still 1.0
// (GL_EQUAL), so the sky costs only the uncovered pixels.
out vec2 vNdc;

void main()
{
    const vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vNdc = p * 2.0 - 1.0;
    gl_Position = vec4(vNdc, 1.0, 1.0);
}
