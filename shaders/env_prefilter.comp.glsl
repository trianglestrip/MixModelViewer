#version 460
// GGX prefilter for the specular IBL cubemap (split-sum, Karis 2013).
// One dispatch per (face, mip): `uRoughness` is mip / (mips - 1).
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(binding = 0) uniform sampler2D uEnv;   // equirectangular linear HDR
layout(rgba16f, binding = 0) writeonly uniform image2D uDst;
uniform int uFace;
uniform int uSize;
uniform float uRoughness;

const float kPi = 3.14159265359;
const uint kSamples = 48u;

vec2 dirToUv(vec3 d)
{
    return vec2(atan(d.y, d.x) / (2.0 * kPi) + 0.5,
                acos(clamp(d.z, -1.0, 1.0)) / kPi);
}

// Direction for a cubemap texel (matches GL face order and sampling math).
vec3 faceDirection(int face, vec2 st)
{
    const vec2 c = st * 2.0 - 1.0; // -1..1, t = 0 at the bottom of the face
    if (face == 0) return normalize(vec3( 1.0, -c.y, -c.x)); // +X
    if (face == 1) return normalize(vec3(-1.0, -c.y,  c.x)); // -X
    if (face == 2) return normalize(vec3(c.x,  1.0,  c.y)); // +Y
    if (face == 3) return normalize(vec3(c.x, -1.0, -c.y)); // -Y
    if (face == 4) return normalize(vec3(c.x, -c.y,  1.0)); // +Z
    return normalize(vec3(-c.x, -c.y, -1.0));               // -Z
}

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

void main()
{
    const ivec2 px = ivec2(gl_GlobalInvocationID.xy);
    if (px.x >= uSize || px.y >= uSize) return;
    const vec2 st = (vec2(px) + 0.5) / float(uSize);
    const vec3 n = faceDirection(uFace, st);
    const vec3 v = n;

    vec3 sum = vec3(0.0);
    float weight = 0.0;
    if (uRoughness < 0.001)
    {
        sum = texture(uEnv, dirToUv(n)).rgb;
        weight = 1.0;
    }
    else
    {
        for (uint i = 0u; i < kSamples; ++i)
        {
            const vec2 xi = hammersley(i, kSamples);
            const vec3 h = importanceSampleGGX(xi, uRoughness, n);
            const vec3 l = normalize(2.0 * dot(v, h) * h - v);
            const float ndl = dot(n, l);
            if (ndl > 0.0)
            {
                sum += texture(uEnv, dirToUv(l)).rgb * ndl;
                weight += ndl;
            }
        }
    }
    imageStore(uDst, px, vec4(weight > 0.0 ? sum / weight : vec3(0.0), 1.0));
}
