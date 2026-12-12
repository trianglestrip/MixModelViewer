#version 460 core

// Weighted blended OIT composite: accum holds sum(color * a * w) and
// sum(a * w); reveal holds product(1 - a). The average color is
// accum.rgb / max(accum.a, eps), and reveal is the background share.
// Drawn over the scene with blending (SRC_ALPHA, ONE_MINUS_SRC_ALPHA) where
// the fragment alpha is (1 - reveal): src * (1 - reveal) + dst * reveal.

uniform sampler2D uAccum;
uniform sampler2D uReveal;

out vec4 fragColor;

void main()
{
    const vec4 accum = texelFetch(uAccum, ivec2(gl_FragCoord.xy), 0);
    const float reveal = texelFetch(uReveal, ivec2(gl_FragCoord.xy), 0).r;
    const vec3 color = accum.rgb / max(accum.a, 1e-4);
    fragColor = vec4(color, 1.0 - reveal);
}
