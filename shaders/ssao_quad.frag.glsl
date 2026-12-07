#version 460 core
#extension GL_ARB_bindless_texture : require

// SSAO composite: multiplies the finished scene by the AO factor.
//
// The caller enables blending with (GL_DST_COLOR, GL_ZERO), so the output
// here is just the grayscale factor: dst = ao * dst. No scene color target
// is needed, which keeps the deferred-style effect out of the main pass.

in vec2 vUv;
layout(bindless_sampler) uniform sampler2D uAo;
out vec4 fragColor;

void main()
{
    const float ao = texture(uAo, vUv).r;
    fragColor = vec4(vec3(ao), 1.0);
}
