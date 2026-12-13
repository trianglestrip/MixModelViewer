#version 460 core
#extension GL_ARB_bindless_texture : require

// Screen-space ambient occlusion (roadmap P1), depth-only.
//
// GTAO core, ported from Intel's XeGTAO (MIT) which implements
// "Practical Realtime Strategies for Accurate Indirect Occlusion" (Jimenez et
// al., 2016). The scene has no guaranteed normal G-buffer: normals come from
// the MRT target when it exists, else from the world-space depth gradient.
// The horizon-based integral replaces the earlier naive 8-tap hemisphere test.
//
// Conventions match the viewer: the projection is ZO (depth in [0,1]) and
// uInvViewProj is the inverse of the same matrix the draw used.

layout(local_size_x = 8, local_size_y = 8) in;
layout(r8, binding = 0) writeonly uniform image2D uOut;

layout(bindless_sampler) uniform sampler2D uDepth;
layout(bindless_sampler) uniform sampler2D uNormal;
uniform mat4 uInvViewProj;
uniform vec2 uSize;        // viewport in pixels
uniform vec3 uCameraPos;   // world eye, for the pixel-radius estimate
uniform float uRadius;     // world-space sample radius
uniform float uIntensity;  // 0..2, 1 = full effect
uniform float uPixelScale; // viewportHeight / (2 tan(fov/2))
uniform int uUseNormalTex;

const float PI = 3.14159265358979323846;
const float PI_HALF = 1.57079632679489661923;
// XeGTAO defaults.
const float kRadiusMultiplier = 1.457;
const float kSampleDistributionPower = 2.0;
const float kFalloffRange = 0.615;
const float kFinalValuePower = 2.2;
// Quality knobs (uniforms so the presets can be A/B'd without a rebuild).
uniform int uSliceCount;
uniform int uStepsPerSlice;

vec3 worldFromDepth(vec2 uv, float d)
{
    vec4 ndc = vec4(uv * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
    vec4 w = uInvViewProj * ndc;
    return w.xyz / w.w;
}

// Fast approximations used by XeGTAO (MIT).
float saturate(float x) { return clamp(x, 0.0, 1.0); }
float fastSqrt(float x)
{
    return uintBitsToFloat(0x1fbd1df5u + (floatBitsToInt(x) >> 1));
}
float fastACos(float inX)
{
    float x = abs(inX);
    float res = -0.156583 * x + PI_HALF;
    res *= fastSqrt(1.0 - x);
    return (inX >= 0.0) ? res : PI - res;
}

void main()
{
    ivec2 px = ivec2(gl_GlobalInvocationID.xy);
    if (px.x >= int(uSize.x) || px.y >= int(uSize.y)) return;

    vec2 uv = (vec2(px) + 0.5) / uSize;
    float d = texture(uDepth, uv).r;
    // Sky / cleared pixels: no occlusion, the composite multiplies by 1.
    if (d >= 1.0) {
        imageStore(uOut, px, vec4(1.0));
        return;
    }

    vec3 P = worldFromDepth(uv, d);
    vec3 N = vec3(0.0, 0.0, 1.0);
    if (uUseNormalTex != 0) {
        vec3 enc = texture(uNormal, uv).xyz * 2.0 - 1.0;
        float lenN = length(enc);
        if (lenN > 1e-5) N = enc / lenN;
    } else {
        vec2 texel = 1.0 / uSize;
        float dx = texture(uDepth, uv + vec2(texel.x, 0.0)).r;
        float dy = texture(uDepth, uv + vec2(0.0, texel.y)).r;
        if (dx < 1.0 && dy < 1.0) {
            vec3 x = worldFromDepth(uv + vec2(texel.x, 0.0), dx);
            vec3 y = worldFromDepth(uv + vec2(0.0, texel.y), dy);
            vec3 nx = cross(x - P, y - P);
            float len = length(nx);
            if (len > 1e-9) N = nx / len;
        }
    }

    const vec3 viewVec = normalize(uCameraPos - P);
    // The depth-gradient normal has an arbitrary sign and the MRT normal can
    // face away on back faces; GTAO's arc math assumes N points at the viewer.
    if (dot(N, viewVec) < 0.0) N = -N;

    // World-space size of one pixel at this depth (approximate: project the
    // neighbouring pixel and take the distance).
    vec2 texel = 1.0 / uSize;
    // Screen-space tangent basis in world space: one texel along +x and +y.
    vec3 pixX = worldFromDepth(uv + vec2(texel.x, 0.0), d) - P;
    vec3 pixY = worldFromDepth(uv + vec2(0.0, texel.y), d) - P;
    float pixWorld = max(length(pixX), 1e-6);
    const vec3 worldTx = normalize(pixX);
    const vec3 worldTy = normalize(pixY);

    const float effectRadius = uRadius * kRadiusMultiplier;
    const float falloffRange = kFalloffRange * effectRadius;
    const float falloffFrom = effectRadius * (1.0 - kFalloffRange);
    const float falloffMul = -1.0 / falloffRange;
    const float falloffAdd = falloffFrom / falloffRange + 1.0;

    const float screenspaceRadius = max(effectRadius / pixWorld, 1.0);
    float visibility = saturate((10.0 - screenspaceRadius) / 100.0) * 0.5;

    // Per-pixel rotation decorrelates the slices.
    float rnd = fract(sin(dot(vec2(px), vec2(12.9898, 78.233))) * 43758.5453);
    float noiseSlice = rnd;
    float noiseSample = fract(rnd * 7.0);

    const float minS = 1.3 / screenspaceRadius;

    for (int slice = 0; slice < uSliceCount; ++slice) {
        float sliceK = (float(slice) + noiseSlice) / float(uSliceCount);
        float phi = sliceK * PI;
        float cosPhi = cos(phi);
        float sinPhi = sin(phi);
        vec2 omega = vec2(cosPhi, -sinPhi) * screenspaceRadius;

        // Slice direction in world space (screen-space direction mapped
        // through the per-pixel tangent basis).
        vec3 directionVec = normalize(cosPhi * worldTx - sinPhi * worldTy);
        vec3 orthoDirectionVec = directionVec - dot(directionVec, viewVec) * viewVec;
        vec3 axisVec = normalize(cross(orthoDirectionVec, viewVec));
        vec3 projectedNormalVec = N - axisVec * dot(N, axisVec);

        float signNorm = sign(dot(orthoDirectionVec, projectedNormalVec));
        float projectedNormalVecLength = length(projectedNormalVec);
        float cosNorm = saturate(dot(projectedNormalVec, viewVec) /
                                 max(projectedNormalVecLength, 1e-6));
        float n = signNorm * fastACos(cosNorm);

        float lowHorizonCos0 = cos(n + PI_HALF);
        float lowHorizonCos1 = cos(n - PI_HALF);
        float horizonCos0 = lowHorizonCos0;
        float horizonCos1 = lowHorizonCos1;

        for (int step = 0; step < uStepsPerSlice; ++step) {
            float stepBaseNoise = float(slice + step * uStepsPerSlice) * 0.6180339887498948482;
            float stepNoise = fract(noiseSample + stepBaseNoise);
            float s = (float(step) + stepNoise) / float(uStepsPerSlice);
            s = pow(s, kSampleDistributionPower) + minS;

            vec2 sampleOffset = s * omega;
            vec2 offsetUv = sampleOffset * texel;

            vec2 uv0 = uv + offsetUv;
            vec2 uv1 = uv - offsetUv;
            float d0 = (uv0.x < 0.0 || uv0.y < 0.0 || uv0.x > 1.0 || uv0.y > 1.0)
                ? 1.0 : texture(uDepth, uv0).r;
            float d1 = (uv1.x < 0.0 || uv1.y < 0.0 || uv1.x > 1.0 || uv1.y > 1.0)
                ? 1.0 : texture(uDepth, uv1).r;
            vec3 samplePos0 = worldFromDepth(uv0, d0);
            vec3 samplePos1 = worldFromDepth(uv1, d1);

            vec3 delta0 = samplePos0 - P;
            vec3 delta1 = samplePos1 - P;
            float dist0 = max(length(delta0), 1e-6);
            float dist1 = max(length(delta1), 1e-6);
            vec3 horizonVec0 = delta0 / dist0;
            vec3 horizonVec1 = delta1 / dist1;

            float weight0 = saturate(dist0 * falloffMul + falloffAdd);
            float weight1 = saturate(dist1 * falloffMul + falloffAdd);

            float shc0 = dot(horizonVec0, viewVec);
            float shc1 = dot(horizonVec1, viewVec);
            shc0 = mix(lowHorizonCos0, shc0, weight0);
            shc1 = mix(lowHorizonCos1, shc1, weight1);

            horizonCos0 = max(horizonCos0, shc0);
            horizonCos1 = max(horizonCos1, shc1);
        }

        // The slight overdarkening on high slopes is compensated like XeGTAO.
        projectedNormalVecLength = mix(projectedNormalVecLength, 1.0, 0.05);

        float h0 = -fastACos(horizonCos1);
        float h1 = fastACos(horizonCos0);
        // Keep the horizon within the hemisphere around the normal (the
        // paper's clamp; XeGTAO leaves it out for speed, but without it a
        // flat plane can produce h beyond n +/- PI/2 and the arc term goes
        // negative - measured as heavy over-occlusion on a convex cube).
        h0 = n + clamp(h0 - n, -PI_HALF, PI_HALF);
        h1 = n + clamp(h1 - n, -PI_HALF, PI_HALF);
        float iarc0 = (cosNorm + 2.0 * h0 * sin(n) - cos(2.0 * h0 - n)) * 0.25;
        float iarc1 = (cosNorm + 2.0 * h1 * sin(n) - cos(2.0 * h1 - n)) * 0.25;
        visibility += projectedNormalVecLength * (iarc0 + iarc1);
    }

    visibility /= float(uSliceCount);
    visibility = pow(max(visibility, 0.0), kFinalValuePower);
    visibility = max(0.03, visibility);
    // uIntensity in [0,2]: 1 = the GTAO term as-is.
    float ao = mix(1.0, visibility, clamp(uIntensity, 0.0, 1.0));
    imageStore(uOut, px, vec4(ao));
}
