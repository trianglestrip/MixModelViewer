#version 460
#extension GL_ARB_bindless_texture : require

// Hi-Z level 0: copy the previous frame's depth buffer into an R32F image.
//
// Depth textures cannot be bound as image units (image load/store is not
// allowed on depth formats), so the pyramid lives in R32F textures. This pass
// is the bridge: texelFetch from the GL_DEPTH_COMPONENT24 copy, store into
// level 0 of the pyramid.

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(bindless_sampler) uniform sampler2D uDepth;
layout(binding = 0, r32f) writeonly uniform image2D uOut;
uniform ivec2 uSize;

void main()
{
    const ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(p, uSize))) return;
    imageStore(uOut, p, vec4(texelFetch(uDepth, p, 0).r));
}
