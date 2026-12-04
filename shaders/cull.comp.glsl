#version 460 core

// Phase 2 of the two-stage cull.
//
// When the file carries a tile table, one workgroup processes one spatial
// tile: workgroups of tiles the tile pass (tile_cull.comp.glsl) marked
// invisible exit before touching any instance, so a zoomed-in view only pays
// the per-instance cost for the tiles the frustum actually hits.
//
// For files without a tile table (written before the tile section existed)
// the shader falls back to one thread per instance across the whole array,
// the pre-tile behaviour.

struct InstanceRecord {
    vec4 q;
    vec3 t;
    float scale;
    uint geometryId;
    uint visible;
    uint propertyId;
    uint tileId;
};

layout(std430, binding = 0) readonly buffer Instances {
    InstanceRecord instances[];
};
layout(std430, binding = 1) writeonly buffer Compact {
    uint visibleIndex[];
};
layout(std430, binding = 2) buffer Counts {
    uint counts[];
};
layout(std430, binding = 3) readonly buffer GeomOffsets {
    uint geomOffset[];
};
struct DrawCommand {
    uint count;
    uint instanceCount;
    uint firstIndex;
    uint baseVertex;
    uint baseInstance;
};
layout(std430, binding = 4) buffer Commands {
    DrawCommand commands[];
};
layout(std430, binding = 6) readonly buffer TileVisible {
    uint tileVisible[];
};
layout(std430, binding = 9) buffer LodCounts {
    uint lodCounts[];
};

uniform vec4 uFrustum[6];
uniform uint uDisableFrustum;
uniform uint uHasTiles;        // 1 = tile table present, 0 = legacy path
uniform uint uAllVisible;      // 1 = the whole scene is inside the frustum,
                               //     tile gating is skipped in phase 2
uniform uint uGroupsPerTile;   // ceil(tileSize / 128), workgroups per tile
uniform uint uTileCount;       // number of tiles in the table
uniform uint uTileSize;        // instances per tile (fixed-size chunks)
uniform uint uInstanceCount;   // total instances, bounds the last partial tile
uniform uint uActiveTileCount;
// LOD classification (opt-in): instances whose projected size is below
// uLodPx pixels are counted per geometry. The counts drive the proxy draw
// pass; until that lands they are pure telemetry.
uniform float uLodPx;
uniform float uPixelScale;   // height / (2 tan(fov/2))
uniform vec3 uCameraPos;

// Tile activation flags. This used to be `uniform uint uTileActivation[1024]`,
// but NVIDIA's GLSL->HLSL translator caps constant registers at 1024: the
// array alone overflowed and the compute program failed to link with C6020
// on GeForce MX550 (it only worked on Intel, which has no such cap). An SSBO
// carries the same flags with no constant-register footprint and avoids a
// 4 KB glUniform1uiv upload every frame.
layout(std430, binding = 8) readonly buffer TileActivation {
    uint tileActivation[];
};

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

// Loads the instance, applies visibility + frustum culling, and appends it
// to its geometry's compact draw list. Tile/activation gates are applied by
// the CALLER: the tile path gates once per workgroup, the legacy path gates
// per thread from the instance's own tileId field.
void appendVisible(const InstanceRecord inst, uint i)
{
    if (uDisableFrustum == 0u) {
        bool inside = true;
        for (int f = 0; f < 6; ++f) {
            if (dot(uFrustum[f], vec4(inst.t, 1.0)) < -inst.scale * 2.0) {
                inside = false;
                break;
            }
        }
        if (!inside) return;
    }

    uint g = inst.geometryId;
    if (uLodPx > 0.0) {
        float d = length(inst.t - uCameraPos);
        float px = d > 1e-3 ? inst.scale * uPixelScale / d : 1e9;
        if (px < uLodPx) atomicAdd(lodCounts[g], 1u);
    }
    uint slot = atomicAdd(counts[g], 1u);
    visibleIndex[geomOffset[g] + slot] = i;

    // atomicMax avoids the write-after-write race that a plain assignment
    // would have when several workgroups finish at different times.
    atomicMax(commands[g].instanceCount, slot + 1u);
}

void main()
{
    // Branch on the uniform, never on tiles.length(): the tile buffers are
    // always bound, but reading an unbound SSBO would be undefined behaviour,
    // and for legacy files tileCount is zero.
    if (uHasTiles != 0u) {
        // Tile path with sub-chunking: one workgroup covers 128 instances of
        // one tile. Keeping one instance per thread preserves the flat
        // dispatch shape of the legacy path, while the whole-tile early exit
        // below removes the per-instance work for tiles the frustum rejected.
        //
        // The instance range is derived arithmetically, NOT from the tile
        // record: reading tiles[tile] here would put a dependent SSBO load
        // (record -> instance addresses -> instances) at the head of every
        // workgroup, which measured 4.5x slower per instance on Iris Xe than
        // computing the address from ids. The converter guarantees fixed-size
        // contiguous tiles, so tile t covers [t * uTileSize, (t+1) * uTileSize).
        const uint group = gl_WorkGroupID.x;
        const uint tile = group / uGroupsPerTile;
        const uint chunk = group - tile * uGroupsPerTile;
        if (tile >= uTileCount) return;
        // Skipped entirely when the CPU proved the whole scene box is inside
        // the frustum: reading tileVisible[tile] puts a dependent SSBO load
        // at the head of every workgroup, which dominates the cost of the
        // full-view case where every tile passes anyway.
        if (uAllVisible == 0u && tileVisible[tile] == 0u) return;
        if (tile >= uActiveTileCount) return;
        if (tileActivation[tile] == 0u) return;

        const uint first = tile * uTileSize + chunk * 128u;
        const uint inChunk = gl_LocalInvocationID.x;
        // uGroupsPerTile is ceil(uTileSize / 128), so a tile smaller than the
        // workgroup size leaves idle threads. Without this guard those
        // threads read past their tile into the next one - instances were
        // appended (and counted) several times, which only stayed correct
        // while tile-size was a multiple of 128.
        if (chunk * 128u + inChunk >= uTileSize) return;
        const uint idx = first + inChunk;
        if (idx < uInstanceCount) {
            const InstanceRecord inst = instances[idx];
            if (inst.visible != 0u) appendVisible(inst, idx);
        }
    } else {
        // Legacy path: one thread per instance over the whole array. The
        // activation gates run per thread from the instance's own tileId.
        const uint i = gl_GlobalInvocationID.x;
        if (i < uint(instances.length())) {
            const InstanceRecord inst = instances[i];
            if (inst.visible == 0u) return;
            if (inst.tileId >= uActiveTileCount) return;
            if (tileActivation[inst.tileId] == 0u) return;
            appendVisible(inst, i);
        }
    }
}
