#version 460
// Split-sum BRDF integration term (Karis 2013): RG16F LUT indexed by
// (NdotV, roughness); the shading pass combines it with the prefiltered
// specular cubemap as F0 * A + B.
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(rg16f, binding = 0) writeonly uniform image2D uDst;
uniform int uSize;

const float kPi = 3.14159265359;
const uint kSamples = 64u;

vec2 hammersley(uint i, uint n)
{
    uint bits = i;
    bits = (bits << 16u) | (bits >> 16u);
    bits = ((bits & 0x55555555u) << 1u) | ((bits & 0xAAAAAAAAu) >> 1u);
    bits = ((bits & 0x33333333u) << 2u) | ((bits & 0xCCCCCCCCu) >> 2u);
    bits = ((bits & 0x0F0F0F0Fu) << 4u) | ((bits & 0xF0F0F0F0u) >> 4u);
    bits = ((bits & 0x00FF00FFu) << 8u) | ((bits & 0xFF00FF00u) >> 8u);
    return vec2(float(i) / float(n), float(bits) * 2.3283064365386963e-10);
}

vec3 importanceSampleGGX(vec2 xi, float roughness, vec3 n)
{
    const float a = roughness * roughness;
    const float phi = 2.0 * kPi * xi.x;
    const float cosTheta = sqrt((1.0 - xi.y) / (1.0 + (a * a - 1.0) * xi.y));
    const float sinTheta = sqrt(max(0.0, 1.0 - cosTheta * cosTheta));
    const vec3 h = vec3(cos(phi) * sinTheta, sin(phi) * sinTheta, cosTheta);
    const vec3 up = abs(n.z) < 0.999 ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
    const vec3 t = normalize(cross(up, n));
    const vec3 b = cross(n, t);
    return normalize(t * h.x + b * h.y + n * h.z);
}

float geometrySchlickGGX(float ndv, float rough)
{
    // IBL k = alpha^2 / 2 with alpha = rough^2 (Filament split-sum).
    const float alpha = rough * rough;
    const float k = alpha * alpha * 0.5;
    return ndv / (ndv * (1.0 - k) + k);
}

float geometrySmith(float ndv, float ndl, float rough)
{
    return geometrySchlickGGX(ndv, rough) * geometrySchlickGGX(ndl, rough);
}

void main()
{
    const ivec2 px = ivec2(gl_GlobalInvocationID.xy);
    if (px.x >= uSize || px.y >= uSize) return;
    const float ndv = max((float(px.x) + 0.5) / float(uSize), 1e-3);
    const float roughness = (float(px.y) + 0.5) / float(uSize);
    const vec3 v = vec3(sqrt(1.0 - ndv * ndv), 0.0, ndv);
    const vec3 n = vec3(0.0, 0.0, 1.0);
    float a = 0.0;
    float b = 0.0;
    for (uint i = 0u; i < kSamples; ++i)
    {
        const vec3 h = importanceSampleGGX(hammersley(i, kSamples), roughness, n);
        const vec3 l = normalize(2.0 * dot(v, h) * h - v);
        const float ndl = max(l.z, 0.0);
        if (ndl > 0.0)
        {
            const float ndh = max(h.z, 0.0);
            const float vdh = max(dot(v, h), 0.0);
            const float g = geometrySmith(ndv, ndl, roughness);
            const float gVis = g * vdh / max(ndh * ndv, 1e-5);
            const float fc = pow(1.0 - vdh, 5.0);
            a += (1.0 - fc) * gVis;
            b += fc * gVis;
        }
    }
    imageStore(uDst, px, vec4(a / float(kSamples), b / float(kSamples), 0.0, 1.0));
}
