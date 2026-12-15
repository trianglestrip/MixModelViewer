#version 460
// Environment background: reconstructs the world-space view ray per pixel and
// samples the equirectangular environment map. Runs after the scene with
// depth == 1.0 (GL_EQUAL), so geometry is never overdraw and the depth buffer
// is untouched (Hi-Z / SSAO / frame hashes stay valid).
in vec2 vNdc;

layout(location = 0) out vec4 fragColor;
layout(location = 1) out vec4 outNormal;
layout(location = 2) out vec4 outVelocity;

uniform sampler2D uEnv;
uniform mat4 uInvViewProj;
uniform mat4 uViewProj;
uniform mat4 uPrevViewProj;
uniform vec3 uCameraPos;
uniform int uHasVelocity;
uniform float uIntensity;

const float kPi = 3.14159265359;

vec2 dirToUv(vec3 d)
{
    return vec2(atan(d.y, d.x) / (2.0 * kPi) + 0.5,
                acos(clamp(d.z, -1.0, 1.0)) / kPi);
}

vec3 acesTonemap(vec3 x)
{
    return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
}

vec3 linearToSrgb(vec3 c)
{
    bvec3 cutoff = lessThanEqual(c, vec3(0.0031308));
    vec3 lower = c * 12.92;
    vec3 higher = 1.055 * pow(max(c, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055;
    return mix(higher, lower, vec3(cutoff));
}

void main()
{
    const vec4 far = uInvViewProj * vec4(vNdc, 1.0, 1.0);
    const vec3 dir = normalize(far.xyz / far.w - uCameraPos);

    const vec3 linear = texture(uEnv, dirToUv(dir)).rgb * uIntensity;
    fragColor = vec4(linearToSrgb(acesTonemap(linear)), 1.0);
    // The sky is not a surface: a sane facing normal keeps consumers that
    // decode the attachment from producing NaN.
    outNormal = vec4(0.5, 0.5, 1.0, 1.0);

    // Rotation-only reprojection: the environment is at infinity, so the
    // direction is projected with w = 0 (no translation). Includes the TAA
    // jitter delta exactly like geometry velocity.
    vec2 vel = vec2(0.0);
    if (uHasVelocity != 0)
    {
        const vec4 cur = uViewProj * vec4(dir, 0.0);
        const vec4 prev = uPrevViewProj * vec4(dir, 0.0);
        if (abs(cur.w) > 1e-6 && abs(prev.w) > 1e-6)
            vel = (cur.xy / cur.w - prev.xy / prev.w) * 0.5;
    }
    outVelocity = vec4(vel, 0.0, 1.0);
}
