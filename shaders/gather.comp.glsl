#version 460 core
#extension GL_NV_gpu_shader5 : require
#extension GL_NV_shader_buffer_load : require

// Post-cull instance gather for the per-instance attribute draw path.
//
// The cull pass writes the compact list (visibleIndex[slot]) and the visible
// count per geometry. This pass copies each visible instance record into a
// contiguous gather buffer at the same slot the draw's instance attributes
// read (baseInstance + gl_InstanceID). The vertex stage then fetches the
// record once per instance instead of once per vertex, removing the
// compact-list + page-table + instance fetch from every vertex invocation.
//
// The gather record keeps the 48-byte instance layout; its `visible` word is
// repurposed as the logical instance index, which the draw needs for
// selection tint and property lookup.

struct InstanceRecord {
    vec4 q;
    vec3 t;
    float scale;
    uint geometryId;
    uint visible;
    uint propertyId;
    uint tileId;
};

// Compact gather record (40 bytes): the draw only needs the transform and the
// geometry/logical-instance ids. propertyId and tileId are never read by the
// vertex stage; property lookups use the logical instance index on the CPU.
// Scalar members only: a vec4 would force the std430 array stride up to 48.
struct GatherRecord {
    float q[4];
    float t[3];
    float scale;
    uint geometryId;
    uint instanceIndex;
};

layout(std430, binding = 0) readonly buffer Instances {
    InstanceRecord instances[];
};
layout(std430, binding = 1) readonly buffer Compact {
    uint visibleIndex[];
};
layout(std430, binding = 2) readonly buffer Counts {
    uint counts[];
};
layout(std430, binding = 3) readonly buffer GeomOffsets {
    uint geomOffset[];
};
layout(std430, binding = 4) readonly buffer SlotToGeom {
    uint slotToGeom[];
};
layout(std430, binding = 5) writeonly buffer Gather {
    GatherRecord gather[];
};
layout(std430, binding = 12) readonly buffer PageTable {
    int chunkSlot[];
};

// Bindless buffer pointers (NV_shader_buffer_load); same convention as the
// cull shader.
uniform uint* uInstancePtr;
uniform int*  uPageTablePtr;
uniform uint  uUseBindlessBuffers;

uniform uint uChunkSize;
uniform uint uChunkCount;
uniform uint uInstanceCount; // total compact-list capacity (slots)
// Rescue count segment (GPU two-pass rescue): the rescue cull appends slots
// after the pass-1 entries, so the effective per-geometry count is the rescue
// one (seeded from the pass-1 count). 0xFFFFFFFFu = no rescue segment.
uniform uint uRescueCountBase;

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

InstanceRecord loadInst(uint idx) {
    if (uUseBindlessBuffers != 0u) {
        uint b = idx * 12u; // 48 bytes / 4
        InstanceRecord r;
        r.q = vec4(uintBitsToFloat(uInstancePtr[b + 0u]), uintBitsToFloat(uInstancePtr[b + 1u]),
                   uintBitsToFloat(uInstancePtr[b + 2u]), uintBitsToFloat(uInstancePtr[b + 3u]));
        r.t = vec3(uintBitsToFloat(uInstancePtr[b + 4u]), uintBitsToFloat(uInstancePtr[b + 5u]),
                   uintBitsToFloat(uInstancePtr[b + 6u]));
        r.scale = uintBitsToFloat(uInstancePtr[b + 7u]);
        r.geometryId = uInstancePtr[b + 8u];
        r.visible    = uInstancePtr[b + 9u];
        r.propertyId = uInstancePtr[b + 10u];
        r.tileId     = uInstancePtr[b + 11u];
        return r;
    }
    return instances[idx];
}

int loadPageSlot(uint c) {
    if (uUseBindlessBuffers != 0u) return uPageTablePtr[c];
    return chunkSlot[c];
}

void main() {
    const uint slot = gl_GlobalInvocationID.x;
    if (slot >= uInstanceCount) return;
    const uint g = slotToGeom[slot];
    const uint base = geomOffset[g];
    uint count = (uRescueCountBase != 0xFFFFFFFFu)
        ? counts[uRescueCountBase + g]
        : counts[g];
    // The cull may count more instances than the geometry's capped slot
    // capacity holds (out-of-core slice): only the stored ones exist.
    count = min(count, geomOffset[g + 1u] - geomOffset[g]);
    if (slot < base || slot >= base + count) return;

    const uint idx = visibleIndex[slot];
    uint fetch = idx;
    if (uChunkCount > 0u) {
        const uint chunk = idx / uChunkSize;
        const uint local = idx - chunk * uChunkSize;
        const int page = (chunk < uChunkCount) ? loadPageSlot(chunk) : -1;
        if (page < 0) return;
        fetch = uint(page) * uChunkSize + local;
    }

    InstanceRecord r = loadInst(fetch);
    GatherRecord rec;
    rec.q[0] = r.q.x; rec.q[1] = r.q.y; rec.q[2] = r.q.z; rec.q[3] = r.q.w;
    rec.t[0] = r.t.x; rec.t[1] = r.t.y; rec.t[2] = r.t.z;
    rec.scale = r.scale;
    rec.geometryId = r.geometryId;
    rec.instanceIndex = idx; // logical instance index for selection/property lookup
    gather[slot] = rec;
}
