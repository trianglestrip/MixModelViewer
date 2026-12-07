#version 460 core
#extension GL_ARB_bindless_texture : require

// Screen-space ambient occlusion (roadmap P1), depth-only.
//
// The scene has no normal G-buffer: normals are reconstructed from the
// depth-image gradient in world space, which is accurate enough for the
// low-frequency contact shadow AO provides. Eight hemisphere samples are
// compared against the stored depth; the result is a multiplier written to
// an R8 image and applied by a fullscreen multiply pass (ssao_quad.frag),
// so the scene never needs an offscreen color target.
//
// Conventions match the viewer: the projection is ZO (glm depth in [0,1])
// and uInvViewProj is the inverse of the same matrix the draw used.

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

vec3 worldFromDepth(vec2 uv, float d)
{
    vec4 ndc = vec4(uv * 2.0 - 1.0, d * 2.0 - 1.0, 1.0);
    vec4 w = uInvViewProj * ndc;
    return w.xyz / w.w;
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

    vec3 p = worldFromDepth(uv, d);
    // Prefer MRT normal (when offscreen MRT is active) for stable contact AO;
    // fallback to depth-gradient reconstruction.
    vec3 n = vec3(0.0, 0.0, 1.0);
    if (uUseNormalTex != 0) {
        vec3 enc = texture(uNormal, uv).xyz * 2.0 - 1.0;
        float lenN = length(enc);
        if (lenN > 1e-5) n = enc / lenN;
    } else {
        // Normal from the world-space depth gradient. One texel step keeps the
        // estimate stable; the sign is irrelevant because the hemisphere test
        // below only keeps front-side samples.
        vec2 texel = 1.0 / uSize;
        float dx = texture(uDepth, uv + vec2(texel.x, 0.0)).r;
        float dy = texture(uDepth, uv + vec2(0.0, texel.y)).r;
        if (dx < 1.0 && dy < 1.0) {
            vec3 x = worldFromDepth(uv + vec2(texel.x, 0.0), dx);
            vec3 y = worldFromDepth(uv + vec2(0.0, texel.y), dy);
            vec3 nx = cross(x - p, y - p);
            float len = length(nx);
            if (len > 1e-9) n = nx / len;
        }
    }

    // World radius -> screen-space sample radius at this pixel's distance.
    float viewDist = max(length(p - uCameraPos), 1e-3);
    float radiusPx = uRadius * uPixelScale / viewDist;
    radiusPx = clamp(radiusPx, 3.0, 96.0);
    vec2 stepUv = vec2(radiusPx) / uSize;

    // Per-pixel rotation decorrelates the sampling pattern; without it the
    // 8 taps read as banding on flat walls.
    float rnd = fract(sin(dot(vec2(px), vec2(12.9898, 78.233))) * 43758.5453);
    float occlusion = 0.0;
    const int kSamples = 8;
    for (int i = 0; i < kSamples; ++i) {
        float ang = float(i) * 6.2831853 / float(kSamples) + rnd * 6.2831853;
        vec2 suv = uv + vec2(cos(ang), sin(ang)) * stepUv;
        if (suv.x < 0.0 || suv.y < 0.0 || suv.x > 1.0 || suv.y > 1.0) continue;
        float sd = texture(uDepth, suv).r;
        if (sd >= 1.0) continue;
        vec3 sp = worldFromDepth(suv, sd);
        vec3 diff = sp - p;
        float dist = length(diff);
        if (dist >= uRadius || dist < 1e-5) continue;
        // Only samples on the front side of the surface contribute.
        if (dot(n, diff) <= 0.02 * uRadius) continue;
        occlusion += 1.0 - dist / uRadius;
    }

    float ao = 1.0 - (occlusion / float(kSamples)) * uIntensity;
    ao = clamp(ao, 0.0, 1.0);
    imageStore(uOut, px, vec4(ao));
}
