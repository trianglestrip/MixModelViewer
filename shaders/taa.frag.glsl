#version 460 core
#extension GL_ARB_bindless_texture : require

in vec2 vUv;
layout(bindless_sampler) uniform sampler2D uCurrent;
layout(bindless_sampler) uniform sampler2D uHistory;
layout(bindless_sampler) uniform sampler2D uVelocity;
uniform int uHasHistory;
uniform vec2 uTexel;
uniform vec2 uJitterUv;
uniform vec2 uPrevJitterUv;

out vec4 fragColor;

void main() {
    vec4 current = texture(uCurrent, vUv);
    if (uHasHistory == 0) { fragColor = current; return; }
    vec2 vel = texture(uVelocity, vUv).rg;
    // Remove jitter delta so reprojection follows motion, not subpixel jitter.
    vec2 prevUv = vUv - (vel - (uJitterUv - uPrevJitterUv));
    if (prevUv.x < 0.0 || prevUv.x > 1.0 || prevUv.y < 0.0 || prevUv.y > 1.0) {
        fragColor = current; return;
    }
    vec4 history = texture(uHistory, prevUv);
    // Variance clipping (3x3) instead of a plain min/max box: tighter in
    // textured regions (less ghosting) while still rejecting stale history.
    vec3 m1 = vec3(0.0);
    vec3 m2 = vec3(0.0);
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            vec3 c = texture(uCurrent, vUv + vec2(x,y) * uTexel).rgb;
            m1 += c;
            m2 += c * c;
        }
    }
    m1 /= 9.0;
    m2 /= 9.0;
    vec3 sigma = sqrt(max(m2 - m1 * m1, vec3(0.0)));
    history.rgb = clamp(history.rgb, m1 - 1.25 * sigma, m1 + 1.25 * sigma);
    float blend = 0.9;
    fragColor = vec4(mix(current.rgb, history.rgb, blend), 1.0);
}
