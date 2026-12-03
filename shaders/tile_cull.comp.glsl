#version 460 core

// Phase 1 of the two-stage cull: one thread per spatial tile.
//
// The tile AABBs are grown by the world-space half-diagonal of every member
// instance at conversion time, so a tile that fails any frustum plane test
// cannot contain visible geometry and the instance pass
// (cull.comp.glsl) skips the tile's whole workgroup. This is the GPU-driven
// analogue of Navisworks' BVH pre-pass: the asymptotic saving comes from
// rejecting buckets of instances, not from making the per-instance test
// cheaper.

struct TileRecord {
    vec4 minAabb;
    vec4 maxAabb;
    uint instanceOffset;
    uint instanceCount;
    uint pad0;
    uint pad1;
};

layout(std430, binding = 0) readonly buffer Tiles {
    TileRecord tiles[];
};
layout(std430, binding = 1) writeonly buffer TileVisible {
    uint tileVisible[];
};

uniform vec4 uFrustum[6];
uniform uint uDisableFrustum;

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint t = gl_GlobalInvocationID.x;
    if (t >= uint(tiles.length())) return;

    if (uDisableFrustum != 0u) {
        tileVisible[t] = 1u;
        return;
    }

    TileRecord tile = tiles[t];
    bool inside = true;
    for (int f = 0; f < 6; ++f) {
        vec4 plane = uFrustum[f];
        // p-vertex: the AABB corner furthest along the plane normal. If even
        // that corner is outside, the whole box is outside.
        vec3 p = vec3(
            plane.x >= 0.0 ? tile.maxAabb.x : tile.minAabb.x,
            plane.y >= 0.0 ? tile.maxAabb.y : tile.minAabb.y,
            plane.z >= 0.0 ? tile.maxAabb.z : tile.minAabb.z);
        if (dot(plane, vec4(p, 1.0)) < 0.0) {
            inside = false;
            break;
        }
    }
    tileVisible[t] = inside ? 1u : 0u;
}
