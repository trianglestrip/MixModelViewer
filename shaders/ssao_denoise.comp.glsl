#version 460 core
#extension GL_ARB_bindless_texture : require

// 3x3 depth-aware denoise for the GTAO term (XeGTAO's spatial filter step,
// simplified): a Gaussian spatial weight times a depth-similarity weight, so
// contact edges keep their sharpness while the slice noise is averaged out.

layout(local_size_x = 8, local_size_y = 8) in;
layout(r8, binding = 0) writeonly uniform image2D uOut;

layout(bindless_sampler) uniform sampler2D uAo;
layout(bindless_sampler) uniform sampler2D uDepth;
uniform vec2 uSize;

void main()
{
    ivec2 px = ivec2(gl_GlobalInvocationID.xy);
    if (px.x >= int(uSize.x) || px.y >= int(uSize.y)) return;

    vec2 uv = (vec2(px) + 0.5) / uSize;
    float centerDepth = texture(uDepth, uv).r;
    if (centerDepth >= 1.0)
    {
        imageStore(uOut, px, vec4(1.0));
        return;
    }

    vec2 texel = 1.0 / uSize;
    float sum = 0.0;
    float weightSum = 0.0;
    for (int y = -1; y <= 1; ++y)
    {
        for (int x = -1; x <= 1; ++x)
        {
            vec2 suv = uv + vec2(float(x), float(y)) * texel;
            float sd = texture(uDepth, suv).r;
            if (sd >= 1.0) continue;
            // Relative depth difference: scale invariant along the depth range.
            float depthDelta = abs(sd - centerDepth);
            float depthWeight = exp(-depthDelta / max(centerDepth * 0.005, 1e-6));
            float spatial = exp(-float(x * x + y * y) / 4.0);
            float w = spatial * depthWeight;
            sum += texture(uAo, suv).r * w;
            weightSum += w;
        }
    }
    float ao = weightSum > 1e-6 ? sum / weightSum : texture(uAo, uv).r;
    imageStore(uOut, px, vec4(ao));
}
