#version 460

// Hi-Z reduction: one level of the max-depth pyramid.
//
// MAX, not average: the pyramid answers "what is the farthest depth recorded
// in this screen region". A tile whose nearest corner is still behind that
// value is provably hidden. Averaging would under-estimate the far depth and
// could cull a tile that is actually visible.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

uniform ivec2 uSrcSize; // size of the source level, in texels
layout(binding = 0, r32f) readonly uniform image2D uSrc;
layout(binding = 1, r32f) writeonly uniform image2D uDst;

void main()
{
    const ivec2 dstSize = max(uSrcSize / 2, ivec2(1));
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, dstSize))) return;

    float m = 0.0;
    for (int dy = 0; dy < 2; ++dy)
        for (int dx = 0; dx < 2; ++dx)
        {
            const ivec2 s = min(p * 2 + ivec2(dx, dy), uSrcSize - 1);
            m = max(m, imageLoad(uSrc, s).r);
        }
    imageStore(uDst, p, vec4(m));
}
