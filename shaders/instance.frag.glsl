#version 460 core

in vec3 vNormal;
in vec3 vWorldPos;
flat in uint vInstanceId;

uniform vec3 uCameraPos;
uniform uint uSelectedId;

out vec4 fragColor;

void main()
{
    vec3 N = normalize(vNormal);
    vec3 L = normalize(vec3(0.45, 0.8, 0.35));
    vec3 V = normalize(uCameraPos - vWorldPos);

    float diffuse = max(dot(N, L), 0.0);
    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0);
    float hemi = 0.5 + 0.5 * N.z;

    vec3 base = vec3(0.62, 0.70, 0.80);
    vec3 color = base * (0.35 + 0.35 * hemi + 0.45 * diffuse) + vec3(0.18, 0.24, 0.32) * rim;

    if (vInstanceId == uSelectedId) {
        color = mix(color, vec3(1.0, 0.65, 0.15), 0.65);
    }

    fragColor = vec4(color, 1.0);
}
