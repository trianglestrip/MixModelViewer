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
    // Neighborhood clamp (3x3) to reduce ghosting.
    vec3 mn = current.rgb;
    vec3 mx = current.rgb;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            vec3 c = texture(uCurrent, vUv + vec2(x,y) * uTexel).rgb;
            mn = min(mn, c);
            mx = max(mx, c);
        }
    }
    history.rgb = clamp(history.rgb, mn, mx);
    float blend = 0.9;
    fragColor = vec4(mix(current.rgb, history.rgb, blend), 1.0);
}
