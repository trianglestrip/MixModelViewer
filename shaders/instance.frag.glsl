#version 460 core

in vec3 vNormal;
in vec3 vWorldPos;
flat in uint vInstanceId;
flat in vec4 vColor;
flat in uint vTriColorFirst;
flat in uint vTriColorCount;
in vec2 vUv;
flat in uint vTextureId;   // 0 = no texture
flat in uint vTexturePool; // 0 = RGBA8 array, 1 = compressed array
flat in uint vNormalTextureId; // normal map entry (0 = none)
in vec4 vClip;
in vec4 vPrevClip;
flat in float vRoughness;
flat in float vMetalness;

// Two texture arrays (GL forbids mixing formats in one object) + one page
// table each: entry -> resident layer (0xFFFFFFFF = evicted under the VRAM
// budget). Sampling an evicted entry falls back to the flat color. The
// material's flags bit 0 selects the pool.
uniform sampler2DArray uTextures0;
uniform sampler2DArray uTextures1;
uniform bool uHasTextures;
layout(std430, binding = 15) readonly buffer TexturePage0 {
    uint texturePage0[];
};
layout(std430, binding = 16) readonly buffer TexturePage1 {
    uint texturePage1[];
};

layout(std430, binding = 9) readonly buffer TriColors {
    uint triColors[];
};

uniform vec3 uCameraPos;
// Distance fog (roadmap P2): blend toward uFogColor between start and end.
uniform bool uFogEnabled;
uniform float uFogStart;
uniform float uFogEnd;
uniform vec3 uFogColor;
// Section plane (roadmap P2): discard the positive side of
// dot(world, uClipAxis) == uClipValue (inverted by uClipInvert).
uniform bool uClipEnabled;
uniform vec3 uClipAxis;
uniform float uClipValue;
uniform bool uClipInvert;
// Key light (roadmap P2 view controls): direction is normalized in the
// shader, intensity scales the light color. Defaults reproduce the previous
// hardcoded values exactly.
uniform vec3 uLightDir;
uniform float uLightIntensity;
// Directional shadow map (depth-only, 2048^2) and its light-space matrix,
// filled by the depth pass in Pipeline::render.
uniform sampler2D uShadowMap;
uniform mat4 uLightViewProj;
uniform int uShadowEnabled;
uniform int uShadowPass;
const float kShadowTexel = 1.0 / 2048.0;

// 3x3 PCF against the light-space depth. Outside the map (or behind the
// light's near plane) the fragment is lit: the map only covers the scene box.
float shadowFactor(vec3 worldPos, vec3 N, vec3 L)
{
    if (uShadowEnabled == 0 || uShadowPass != 0) return 1.0;
    vec4 lp = uLightViewProj * vec4(worldPos, 1.0);
    if (lp.w <= 0.0) return 1.0;
    vec3 sc = lp.xyz / lp.w * 0.5 + 0.5;
    if (sc.x < 0.0 || sc.x > 1.0 || sc.y < 0.0 || sc.y > 1.0 || sc.z > 1.0) return 1.0;
    // Slope-scaled bias: grazing surfaces need more.
    const float bias = max(0.0015 * (1.0 - dot(N, L)), 0.0004);
    float sum = 0.0;
    for (int y = -1; y <= 1; ++y)
        for (int x = -1; x <= 1; ++x)
        {
            const float d = texture(uShadowMap, sc.xy + vec2(x, y) * kShadowTexel).r;
            sum += (sc.z - bias > d) ? 0.0 : 1.0;
        }
    return sum / 9.0;
}
// Per-instance selection mask (binding 11), uploaded on selection changes.
// Multi-select highlight reads it by the flat instance id the vertex stage
// forwards, so no per-frame uniform is needed.
layout(std430, binding = 11) readonly buffer Selection {
    uint selection[];
};
// Feature-edge pass (roadmap P0 "shaded with edges"): 1 = flat edge color,
// no lighting. The edge pass shares program/vertex stage with the triangle
// pass, so this switch is cheaper than a second draw program.
uniform int uEdgeMode;
// Monochrome review mode (roadmap P1): replaces the per-instance albedo with
// a neutral grey while keeping the PBR response, so shape and depth cues
// survive without the color coding.
uniform int uMono;
// Physically based shading parameters (GGX specular + ACES tone mapping).
uniform float uRoughness;
uniform float uMetalness;
// Image-based ambient lighting: 3rd-order SH irradiance of the environment
// (z-up world) and an intensity gate (0 = analytic hemisphere fallback). The
// SH is projected from the active environment map, or from the procedural
// sky when none is loaded.
uniform vec3 uSh[9];
uniform float uAmbientIntensity;
// Environment IBL specular: prefiltered radiance cubemap (mips = roughness)
// plus the split-sum BRDF LUT. uEnvEnabled = 0 keeps the cheap SH reflection
// path, so the default (no environment) stays byte-identical.
uniform samplerCube uEnvSpec;
uniform sampler2D uEnvBrdf;
uniform int uEnvEnabled;
uniform int uEnvMips;
uniform float uEnvIntensity;

// Irradiance from the SH coefficients (band-convolved on the CPU).
vec3 shIrradiance(vec3 n)
{
    return max(vec3(0.0),
          uSh[0] * 0.282095
        + uSh[1] * (0.488603 * n.y) + uSh[2] * (0.488603 * n.z)
        + uSh[3] * (0.488603 * n.x)
        + uSh[4] * (1.092548 * n.x * n.y) + uSh[5] * (1.092548 * n.y * n.z)
        + uSh[6] * (0.315392 * (3.0 * n.z * n.z - 1.0))
        + uSh[7] * (1.092548 * n.x * n.z)
        + uSh[8] * (0.546274 * (n.x * n.x - n.y * n.y)));
}
uniform vec3 uMonoAlbedo;
uniform bool uHasTriColors;

layout(location=0) out vec4 fragColor;
layout(location=1) out vec4 outNormal;
layout(location=2) out vec2 outVelocity;
// Weighted blended OIT (McGuire & Bavoil): with uOit set, the transparent
// pass accumulates premultiplied color in attachment 0 and revealage in
// attachment 1 (outNormal) instead of blending in draw order.
uniform int uOit;

// Feature-edge ink. Kept display-referred because the triangle pass output
// is already sRGB-encoded; a linear value here would read almost black.
const vec3 kEdgeColor = vec3(0.08, 0.09, 0.11);

// Schlick Fresnel. Dielectric F0 is 4% reflectance; metals take their
// base color as F0.
vec3 fresnelSchlick(float cosTheta, vec3 F0)
{
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

// GGX/Trowbridge-Reitz normal distribution.
float distributionGGX(vec3 N, vec3 H, float rough)
{
    float a = rough * rough;
    float a2 = a * a;
    float ndh = max(dot(N, H), 0.0);
    float d = ndh * ndh * (a2 - 1.0) + 1.0;
    return a2 / (3.14159265 * d * d + 1e-7);
}

// Smith geometry term with Schlick-GGX (k = rough^2 / 2, IBL-free direct light).
float geometrySchlickGGX(float ndv, float k)
{
    return ndv / (ndv * (1.0 - k) + k);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float rough)
{
    float ndv = max(dot(N, V), 0.0);
    float ndl = max(dot(N, L), 0.0);
    float k = rough * rough * 0.5;
    return geometrySchlickGGX(ndv, k) * geometrySchlickGGX(ndl, k);
}

// ACES filmic tone mapping (Narkowicz approximation). Maps linear HDR to
// display-referred linear.
vec3 acesTonemap(vec3 x)
{
    return clamp((x * (2.51 * x + 0.03)) / (x * (2.43 * x + 0.59) + 0.14), 0.0, 1.0);
}

// Exact linear -> sRGB (IEC 61966-2-1). The default framebuffer is not
// sRGB-capable and ImGui draws display-referred values, so the scene must
// encode gamma itself to match.
vec3 linearToSrgb(vec3 c)
{
    bvec3 cutoff = lessThanEqual(c, vec3(0.0031308));
    vec3 lower = c * 12.92;
    vec3 higher = 1.055 * pow(max(c, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055;
    return mix(higher, lower, vec3(cutoff));
}

void main()
{
    // Shadow depth pass: the target has no color attachment and the color
    // mask is off, so skip the whole shading path.
    if (uShadowPass != 0) { fragColor = vec4(1.0); return; }
    if (uClipEnabled) {
        const float c = dot(vWorldPos, uClipAxis) - uClipValue;
        if (uClipInvert ? (c < 0.0) : (c > 0.0)) discard;
    }
    vec3 Nout = normalize(vNormal);
    if (!gl_FrontFacing) Nout = -Nout;
    vec2 ndc = vClip.xy / max(abs(vClip.w), 1e-6);
    vec2 prevNdc = vPrevClip.xy / max(abs(vPrevClip.w), 1e-6);
    vec2 velocity = (ndc - prevNdc) * 0.5; // clip->uv delta
    if (uOit == 0) {
        outNormal = vec4(Nout * 0.5 + 0.5, 1.0);
        outVelocity = velocity;
    }

    if (uEdgeMode != 0) {
        // Edges never write depth, so the depth buffer keeps the triangle
        // pass state exactly as before (frame hashes are unaffected when the
        // feature is off, and identical to the triangle-only image when it
        // is on).
        fragColor = vec4(kEdgeColor, 1.0);
        return;
    }

    // Two-sided lighting: interior surfaces of open shells and mirrored
    // instances (whose screen winding is flipped) shade with the normal
    // pointing at the viewer. With backface culling enabled this is a
    // no-op - culled fragments never reach the depth test.
    vec3 N = normalize(vNormal);
    if (!gl_FrontFacing) N = -N;
    vec3 L = normalize(uLightDir);
    vec3 V = normalize(uCameraPos - vWorldPos);
    vec3 H = normalize(V + L);

    vec3 baseColor = vColor.rgb;
    // Final alpha starts from the vertex-resolved instance*material product;
    // per-face alpha replaces it (see below) and texture alpha multiplies in.
    float alpha = vColor.a;
    if (uHasTriColors && vTriColorCount > 0u) {
        uint tri = uint(gl_PrimitiveID);
        if (tri < vTriColorCount) {
            uint c = triColors[vTriColorFirst + tri];
            vec4 srgb = vec4(float(c & 0xffu), float((c >> 8u) & 0xffu),
                             float((c >> 16u) & 0xffu), float((c >> 24u) & 0xffu)) / 255.0;
            // decode sRGB like instance color
            bvec3 cutoff = lessThanEqual(srgb.rgb, vec3(0.04045));
            vec3 lower = srgb.rgb / 12.92;
            vec3 higher = pow((srgb.rgb + 0.055) / 1.055, vec3(2.4));
            baseColor = mix(higher, lower, vec3(cutoff));
            // Per-face alpha REPLACES the vertex alpha when present: the
            // material table is derived from triColors[0] by the converter,
            // so instance and triColor alphas usually describe the same
            // authored opacity - multiplying them would square it
            // (0.749^2 = 0.56). Precedence: triColor > instance x material.
            alpha = srgb.a;
        }
    }
    // Texture overrides the flat color when the material references one.
    // The texture array uses an sRGB internal format, so the hardware already
    // returns linear values - no manual decode here.
    if (uHasTextures && vTextureId != 0u) {
        if (vTexturePool == 0u && vTextureId < texturePage0.length()) {
            const uint layer = texturePage0[vTextureId];
            if (layer != 0xFFFFFFFFu)
            {
                const vec4 tex = texture(uTextures0, vec3(vUv, float(layer)));
                baseColor = tex.rgb;
                alpha *= tex.a;
            }
        } else if (vTexturePool == 1u && vTextureId < texturePage1.length()) {
            const uint layer = texturePage1[vTextureId];
            if (layer != 0xFFFFFFFFu)
            {
                const vec4 tex = texture(uTextures1, vec3(vUv, float(layer)));
                baseColor = tex.rgb;
                alpha *= tex.a;
            }
        }
    }
    // Normal mapping: sample the material's normal map (same pools/page
    // tables as base color), decode [0,1] -> [-1,1] and rotate it into world
    // space with a derivative-based cotangent frame (the FVM carries no
    // tangents). Skipped for evicted entries, matching the base-color
    // fallback.
    if (uHasTextures && vNormalTextureId != 0u)
    {
        uint layer = 0xFFFFFFFFu;
        const bool pool0 = vTexturePool == 0u;
        if (pool0 && vNormalTextureId < texturePage0.length())
            layer = texturePage0[vNormalTextureId];
        else if (!pool0 && vNormalTextureId < texturePage1.length())
            layer = texturePage1[vNormalTextureId];
        if (layer != 0xFFFFFFFFu)
        {
            const vec4 texN = pool0
                ? texture(uTextures0, vec3(vUv, float(layer)))
                : texture(uTextures1, vec3(vUv, float(layer)));
            vec3 nTex = texN.xyz * 2.0 - 1.0;
            // Cotangent frame (Christian Schueler): solve for T, B in the
            // plane using the world-position and UV derivatives.
            const vec3 dp1 = dFdx(vWorldPos);
            const vec3 dp2 = dFdy(vWorldPos);
            const vec2 duv1 = dFdx(vUv);
            const vec2 duv2 = dFdy(vUv);
            const vec3 dp2perp = cross(dp2, N);
            const vec3 dp1perp = cross(N, dp1);
            vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
            vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
            const float invmax = inversesqrt(max(dot(T, T), dot(B, B)));
            N = normalize(mat3(T * invmax, B * invmax, N) * nTex);
        }
    }
    vec3 albedo = max(baseColor, vec3(0.02));
    if (uMono != 0) albedo = uMonoAlbedo;

    // Cook-Torrance direct light, single key directional light.
    vec3 lightColor = vec3(1.0, 0.97, 0.92) * uLightIntensity;
    lightColor *= shadowFactor(vWorldPos, N, L);
    // Per-vertex surface parameters: the GPU-driven path forwards the global
    // overrides unchanged; the baseline path bakes per-face values.
    // Specular anti-aliasing (normal filtering): a surface whose normals vary
    // quickly across a pixel aliases the GGX highlight into fireflies. Clamp
    // the roughness by the normal's screen-space variance (Filament's
    // kernelRoughness): variance = 0.25 * (|dN/dx|² + |dN/dy|²), capped at
    // 0.18 so flat geometry keeps its authored roughness.
    float roughness = vRoughness;
    {
        vec3 dNdx = dFdx(N);
        vec3 dNdy = dFdy(N);
        const float variance = 0.25 * (dot(dNdx, dNdx) + dot(dNdy, dNdy));
        roughness = clamp(roughness + min(2.0 * variance, 0.18), 0.0, 1.0);
    }
    const float metalness = vMetalness;
    vec3 F0 = mix(vec3(0.04), albedo, metalness);
    float ndl = max(dot(N, L), 0.0);

    float D = distributionGGX(N, H, roughness);
    float G = geometrySmith(N, V, L, roughness);
    vec3 F = fresnelSchlick(max(dot(H, V), 0.0), F0);
    vec3 specular = (D * G * F) / max(4.0 * max(dot(N, V), 1e-4) * max(ndl, 1e-4), 1e-4);
    vec3 kD = (1.0 - F) * (1.0 - metalness);

    // Hemisphere ambient: cool sky above, warm bounce below, scaled to
    // roughly preserve the legacy brightness under tone mapping.
    vec3 sky = vec3(0.42, 0.50, 0.62);
    vec3 ground = vec3(0.24, 0.22, 0.20);
    vec3 ambient = mix(ground, sky, 0.5 + 0.5 * N.z) * albedo * (1.0 - metalness * 0.5) * 1.35;
    if (uAmbientIntensity > 0.0)
    {
        if (uEnvEnabled != 0)
        {
            // Environment IBL: SH diffuse irradiance projected from the
            // environment, plus split-sum specular (prefiltered cubemap
            // radiance for the roughness + BRDF LUT term, Karis 2013).
            vec3 irr = shIrradiance(N);
            vec3 diffuseIBL = albedo * (1.0 - metalness) * irr / 3.14159265;
            vec3 R = reflect(-V, N);
            const float lod = roughness * float(max(uEnvMips - 1, 0));
            vec3 pre = textureLod(uEnvSpec, R, lod).rgb;
            vec2 ab = texture(uEnvBrdf, vec2(max(dot(N, V), 0.0), roughness)).rg;
            vec3 specularIBL = pre * (F0 * ab.x + ab.y);
            ambient = (diffuseIBL + specularIBL) * uEnvIntensity * uAmbientIntensity;
        }
        else
        {
            // Legacy path, kept byte-identical to the pre-environment shader:
            // SH irradiance for diffuse plus a cheap reflection term. Do not
            // refactor this expression - the default frame/color hashes are
            // compared bit for bit.
            vec3 irr = shIrradiance(N);
            vec3 R = reflect(-V, N);
            vec3 envSpec = shIrradiance(R);
            ambient = (albedo * (1.0 - metalness) * irr / 3.14159265 +
                       envSpec * F0 * (1.0 - roughness * 0.7)) * uAmbientIntensity;
        }
    }

    // Fresnel-driven rim keeps silhouette readability on dark parts.
    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.5);
    ambient += vec3(0.20, 0.28, 0.38) * rim * (0.35 + 0.65 * F0.b);

    vec3 linear = (kD * albedo / 3.14159265 + specular) * lightColor * ndl + ambient;

    // Tone map and encode gamma; alpha stays authored sRGB.
    vec3 color = linearToSrgb(acesTonemap(linear));

    if (uFogEnabled) {
        const float dist = length(vWorldPos - uCameraPos);
        const float f = clamp((dist - uFogStart) / max(uFogEnd - uFogStart, 1e-4), 0.0, 1.0);
        color = mix(color, uFogColor, f);
    }

    if (selection[vInstanceId] != 0u) {
        color = mix(color, vec3(1.0, 0.65, 0.15), 0.65);
    }

    if (uOit != 0) {
        // Depth weight: nearer fragments dominate, so the result is close to
        // a sorted blend without any ordering.
        const float z = max(length(vWorldPos - uCameraPos), 1e-3);
        const float w = alpha * clamp(0.03 / (1e-5 + pow(z / 200.0, 4.0)), 1e-2, 3e3);
        fragColor = vec4(color * alpha * w, alpha * w);
        outNormal = vec4(1.0 - alpha);
    } else {
        fragColor = vec4(color, alpha);
    }
}
