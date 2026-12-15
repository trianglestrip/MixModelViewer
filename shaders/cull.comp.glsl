#version 460 core
#extension GL_NV_gpu_shader5 : require
#extension GL_NV_shader_buffer_load : require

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
layout(std430, binding = 18) buffer TileDrawn {
    uint tileDrawn[];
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
// Per-geometry AABB: the instance world bound must be built from it instead
// of assuming the geometry is centred on the instance translation. IFC-derived
// meshes keep their own local frame far from the object origin (measured up to
// 55 m on S1_Electrical), so a translation-only test culled instances whose
// visible geometry was still inside the frustum.
struct GeometryRecord {
    uint firstIndex;
    uint count;
    uint baseVertex;
    uint padding;
    vec3 min;
    vec3 extent;
};
layout(std430, binding = 7) readonly buffer GeometryRecords {
    GeometryRecord geometryRecords[];
};
layout(std430, binding = 6) readonly buffer TileVisible {
    uint tileVisible[];
};
layout(std430, binding = 9) buffer LodCounts {
    uint lodCounts[];
};
// Shared proxy list (interaction LOD degrade): element 0 is the instance
// count, elements 1.. are instance indices. Zeroed by the reset pass every
// frame; filled here when the proxy path is active and consumed by the draw
// pass in the same frame through the extra indirect command.
layout(std430, binding = 10) buffer ProxyList {
    uint proxy[];
};
// Per-instance selection mask (1 uint per instance). Isolate mode drops the
// instances that are not selected; the same buffer drives the highlight tint
// in the draw shader, so selection state has one source of truth on the GPU.
layout(std430, binding = 11) readonly buffer Selection {
    uint selection[];
};
// Virtualized instance residency page table (chunk -> resident slot, -1 missing).
layout(std430, binding = 12) readonly buffer PageTable {
    int chunkSlot[];
};
// Retest pass compact list (binding 13): rejected tile ids, capped.
layout(std430, binding = 13) readonly buffer RetestList { uint retestCount; uint retestTileIds[]; };
// Bindless buffer pointers (NV_shader_buffer_load). When enabled, instance/page-table
// are accessed by GPU address instead of SSBO binding.
uniform uint* uInstancePtr;
uniform int*  uPageTablePtr;
uniform uint  uUseBindlessBuffers;

uniform vec4 uFrustum[6];
uniform uint uDisableFrustum;
uniform uint uHasTiles;
// Section plane (roadmap P2): reject instances whose whole world sphere is on
// the removed side. The fragment stage discards the remaining clipped pixels.
uniform uint uClipEnabled;
uniform vec3 uClipAxis;
uniform float uClipValue;
uniform uint uClipInvert;        // 1 = tile table present, 0 = legacy path
uniform uint uAllVisible;      // 1 = the whole scene is inside the frustum,
uniform uint uRetestOccluded; // 1 = second pass: process only Hi-Z-occluded tiles
                               //     tile gating is skipped in phase 2
uniform uint uGroupsPerTile;   // ceil(tileSize / 128), workgroups per tile
// Flat dispatch for small tiles: 1 = one thread per instance instead of
// tileCount * ceil(tileSize/128) workgroups. A tile smaller than one
// workgroup (tileSize < 128) wastes (128 - tileSize)/128 of every workgroup;
// at 77.5k tiles x 4 instances that is 9.9M threads for 310k instances (32x
// oversubscription). The tile gates then run per thread from inst.tileId.
uniform uint uFlatDispatch;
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
// Command slot of the proxy draw (index 2*geometryCount in the command
// buffer). 0xFFFFFFFFu = proxy path disabled this frame; below-threshold
// instances then only feed the lodCounts telemetry as before.
uniform uint uProxyCmdIndex;
// First edge command slot (index geometryCount); uEdgeCmdBase + g is the
// edge command of geometry g. 0xFFFFFFFFu = feature edges are not drawn this
// frame, so the cull pass skips the extra atomic.
uniform uint uEdgeCmdBase;
// GPU two-pass occlusion rescue (opt-in). Pass 2 writes into the rescue
// segments: uCommandBase offsets the triangle command, uCountBase offsets the
// visible count (seeded from the pass-1 count so compact-list slots are only
// appended). uRescuePass = 1 makes the command continue after the pass-1
// entries (baseInstance) so the second MDI draws only rescued instances.
// All zero by default, which is exactly the pass-1 behaviour.
uniform uint uCommandBase;
uniform uint uCountBase;
uniform uint uRescuePass;
// Isolate mode (roadmap P1 multi-select): 1 = only selected instances are
// culled in, 0 = selection is highlight-only. The selection mask lives in
// binding 11 and is uploaded on change, never per frame.
uniform uint uIsolate;
uniform uint uChunkSize;
uniform uint uChunkCount;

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

mat3 quatToMat3(vec4 q)
{
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float x2 = x + x, y2 = y + y, z2 = z + z;
    float xx = x * x2, xy = x * y2, xz = x * z2;
    float yy = y * y2, yz = y * z2, zz = z * z2;
    float wx = w * x2, wy = w * y2, wz = w * z2;
    return mat3(
        1.0 - (yy + zz), xy + wz, xz - wy,
        xy - wz, 1.0 - (xx + zz), yz + wx,
        xz + wy, yz - wx, 1.0 - (xx + yy)
    );
}

// Loads the instance, applies visibility + frustum culling, and appends it
// to its geometry's compact draw list. Tile/activation gates are applied by
// the CALLER: the tile path gates once per workgroup, the legacy path gates
// per thread from the instance's own tileId field.
void appendVisible(const InstanceRecord inst, uint i)
{
    // World bounding sphere of the instance. The geometry's local AABB is
    // NOT necessarily centred on the instance origin (IFC-derived assets
    // keep local frames up to tens of metres away), so the frustum test must
    // use the transformed AABB centre; a translation-only point test culled
    // instances whose visible geometry was still inside the view.
    const GeometryRecord geom = geometryRecords[inst.geometryId];
    // Geometry slab residency: an evicted chunk has its record count zeroed
    // (the slot was reused), so skip instead of drawing another chunk's mesh.
    if (geom.count == 0u) return;
    const mat3 R = quatToMat3(inst.q);
    const vec3 localCenter = geom.min + geom.extent * 0.5;
    const vec3 worldCenter = R * (localCenter * inst.scale) + inst.t;
    const float radius = 0.5 * length(geom.extent) * abs(inst.scale);

    if (uDisableFrustum == 0u) {
        bool inside = true;
        for (int f = 0; f < 6; ++f) {
            if (dot(uFrustum[f], vec4(worldCenter, 1.0)) < -radius) {
                inside = false;
                break;
            }
        }
        if (!inside) return;
    }

    if (uClipEnabled != 0u) {
        const float c = dot(worldCenter, uClipAxis) - uClipValue;
        if (uClipInvert != 0u ? (c < -radius) : (c > radius)) return;
    }

    uint g = inst.geometryId;
    if (uLodPx > 0.0) {
        float d = length(worldCenter - uCameraPos);
        // Projected diameter of the instance's TRUE world bound. inst.scale
        // alone under-estimates IFC assets whose geometry local frame sits
        // far from the instance origin (Dordrecht: 91% of the city was
        // classified sub-2px and flipped to proxy boxes while interacting).
        // radius already covers |extent|/2 * |scale| for the transformed AABB.
        float px = d > 1e-3 ? 2.0 * radius * uPixelScale / d : 1e9;
        if (px < uLodPx) {
            atomicAdd(lodCounts[g], 1u);
            // Interaction-only proxy degrade: route the below-threshold
            // instance to the shared proxy list instead of its geometry's
            // compact list. The draw pass renders it as a 12-triangle AABB
            // box through the extra indirect command (uProxyCmdIndex), so
            // the frame keeps every visible instance, just coarser. Idle
            // frames disable the routing and draw full geometry.
            if (uProxyCmdIndex != 0xFFFFFFFFu) {
                uint slot = atomicAdd(proxy[0], 1u);
                proxy[1u + slot] = i;
                // Same write-race avoidance as the per-geometry command.
                atomicMax(commands[uProxyCmdIndex].instanceCount, slot + 1u);
                return;
            }
        }
    }
    uint slot = atomicAdd(counts[uCountBase + g], 1u);
    // Out-of-core slot cap: geomOffset[G] is the sentinel total, so the
    // geometry's capped capacity is a simple difference. Dropped instances
    // stay counted (statistics) but are never written or drawn.
    if (slot >= geomOffset[g + 1u] - geomOffset[g]) return;
    visibleIndex[geomOffset[g] + slot] = i;
    // Coverage feedback: how many instances of this tile survived culling.
    atomicAdd(tileDrawn[inst.tileId], 1u);

    if (uRescuePass != 0u) {
        // Rescue: the count segment was seeded with the pass-1 counts, so
        // slot continues after them. Point the rescue command at exactly the
        // appended range so the second MDI never redraws pass-1 instances.
        // Guard the subtraction: if the seed copy is missing, slot < pass1
        // and the unsigned difference would explode the instance count.
        uint pass1 = counts[g];
        if (slot >= pass1) {
            commands[uCommandBase + g].baseInstance = geomOffset[g] + pass1;
            atomicMax(commands[uCommandBase + g].instanceCount, slot - pass1 + 1u);
        }
        return;
    }
    // atomicMax avoids the write-after-write race that a plain assignment
    // would have when several workgroups finish at different times.
    atomicMax(commands[g].instanceCount, slot + 1u);
    // Feature-edge command: same compact list, second half of the command
    // array. The edge pass draws GL_LINES with depth writes disabled, so it
    // depends on the exact same visible set as the triangle pass.
    if (uEdgeCmdBase != 0xFFFFFFFFu)
        atomicMax(commands[uEdgeCmdBase + g].instanceCount, slot + 1u);
}

InstanceRecord loadInst(uint idx) {
    if (uUseBindlessBuffers != 0u) {
        uint b = idx * 12u; // 48 bytes / 4
        InstanceRecord r;
        r.q = vec4(uintBitsToFloat(uInstancePtr[b+0u]), uintBitsToFloat(uInstancePtr[b+1u]),
                   uintBitsToFloat(uInstancePtr[b+2u]), uintBitsToFloat(uInstancePtr[b+3u]));
        r.t = vec3(uintBitsToFloat(uInstancePtr[b+4u]), uintBitsToFloat(uInstancePtr[b+5u]),
                   uintBitsToFloat(uInstancePtr[b+6u]));
        r.scale = uintBitsToFloat(uInstancePtr[b+7u]);
        r.geometryId = uInstancePtr[b+8u];
        r.visible    = uInstancePtr[b+9u];
        r.propertyId = uInstancePtr[b+10u];
        r.tileId     = uInstancePtr[b+11u];
        return r;
    }
    return instances[idx];
}
int loadPageSlot(uint c) {
    if (uUseBindlessBuffers != 0u) return uPageTablePtr[c];
    return chunkSlot[c];
}
void main()
{
    // Branch on the uniform, never on tiles.length(): the tile buffers are
    // always bound, but reading an unbound SSBO would be undefined behaviour,
    // and for legacy files tileCount is zero.
    if (uHasTiles != 0u && uFlatDispatch == 0u) {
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
        uint tile = group / uGroupsPerTile;
        const uint chunk = group - tile * uGroupsPerTile;
        if (uRetestOccluded != 0u) {
            // Compact rejected-tile list mode (strict cap).
            if (tile >= retestCount) return;
            tile = retestTileIds[tile];
            if (tile >= uTileCount) return;
            // Rescue pass: only tiles the fresh pyramid now marks visible.
            if (uRescuePass != 0u && tileVisible[tile] == 0u) return;
        } else {
            if (tile >= uTileCount) return;
            // Skipped entirely when the CPU proved the whole scene box is inside
            // the frustum: reading tileVisible[tile] puts a dependent SSBO load
            // at the head of every workgroup, which dominates the cost of the
            // full-view case where every tile passes anyway.
            if (uAllVisible == 0u) {
                if (tileVisible[tile] == 0u) return;
            }
            if (tile >= uActiveTileCount) return;
            if (tileActivation[tile] == 0u) return;
        }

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
            uint fetchIdx = idx;
            bool resident = true;
            if (uChunkCount > 0u) {
                uint c = idx / uChunkSize;
                uint lo = idx - c * uChunkSize;
                int sl = loadPageSlot(c);
                if (sl < 0) resident = false;
                else fetchIdx = uint(sl) * uChunkSize + lo;
            }
            if (resident) {
                const InstanceRecord inst = loadInst(fetchIdx);
                if (inst.visible != 0u &&
                    (uIsolate == 0u || selection[idx] != 0u))
                    appendVisible(inst, idx);
            }
        }
    } else {
        // Flat path: one thread per instance. Used for legacy files (no tile
        // table) and for tile files whose tiles are smaller than one
        // workgroup (uFlatDispatch = 1): dispatching one workgroup per tile
        // there spawns up to 32x more invocations than instances. The tile
        // visibility/activation gates then run per thread from the instance's
        // own tileId (instances are stored contiguously per tile, so a warp
        // still reads one tile flag).
        const uint i = gl_GlobalInvocationID.x;
        if (i < uInstanceCount) {
            uint fetchIdx = i;
            if (uChunkCount > 0u) {
                uint c = i / uChunkSize;
                uint lo = i - c * uChunkSize;
                int sl = loadPageSlot(c);
                if (sl < 0) return;
                fetchIdx = uint(sl) * uChunkSize + lo;
            }
            const InstanceRecord inst = loadInst(fetchIdx);
            if (inst.visible == 0u) return;
            if (uHasTiles != 0u) {
                if (inst.tileId >= uActiveTileCount) return;
                if (uAllVisible == 0u && inst.tileId < uTileCount &&
                    tileVisible[inst.tileId] == 0u) return;
            }
            if (inst.tileId >= uActiveTileCount) return;
            if (tileActivation[inst.tileId] == 0u) return;
            if (uIsolate != 0u && selection[i] == 0u) return;
            appendVisible(inst, i);
        }
    }
}
