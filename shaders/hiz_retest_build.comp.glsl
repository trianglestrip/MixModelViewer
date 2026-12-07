#version 430
layout(local_size_x = 256) in;

// Build compact list of Hi-Z-rejected active tiles for the retest pass.
// Output (binding 13): [count, tileId0, tileId1, ...]
layout(std430, binding = 13) buffer RetestList { uint retestCount; uint retestTileIds[]; };
layout(std430, binding = 5) readonly buffer TileVisible { uint tileVisible[]; };
layout(std430, binding = 8) readonly buffer Activation { uint tileActivation[]; };

uniform uint uTileCount;
uniform uint uRetestMax;

void main()
{
    uint t = gl_GlobalInvocationID.x;
    if (t >= uTileCount) return;
    if (tileActivation[t] == 0u) return;
    if (tileVisible[t] != 0u) return;
    uint idx = atomicAdd(retestCount, 1u);
    if (idx >= uRetestMax) return;
    retestTileIds[idx] = t;
}
