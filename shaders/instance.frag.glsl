#version 460 core

in vec3 vNormal;
in vec3 vWorldPos;
flat in uint vInstanceId;
flat in vec4 vColor;

uniform vec3 uCameraPos;
uniform uint uSelectedId;

out vec4 fragColor;

void main()
{
    // Two-sided lighting: interior surfaces of open shells and mirrored
    // instances (whose screen winding is flipped) shade with the normal
    // pointing at the viewer. With backface culling enabled this is a
    // no-op - culled fragments never reach the depth test.
    vec3 N = normalize(vNormal);
    if (!gl_FrontFacing) N = -N;
    vec3 L = normalize(vec3(0.45, 0.8, 0.35));
    vec3 V = normalize(uCameraPos - vWorldPos);

    float diffuse = max(dot(N, L), 0.0);
    float rim = pow(1.0 - max(dot(N, V), 0.0), 3.0);
    float hemi = 0.5 + 0.5 * N.z;

    vec3 color = vColor.rgb * (0.35 + 0.35 * hemi + 0.45 * diffuse) + vec3(0.18, 0.24, 0.32) * rim;

    if (vInstanceId == uSelectedId) {
        color = mix(color, vec3(1.0, 0.65, 0.15), 0.65);
    }

    fragColor = vec4(color, vColor.a);
}
