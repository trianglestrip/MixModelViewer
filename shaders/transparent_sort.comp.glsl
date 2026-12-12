#version 460 core

// Per-instance far-to-near sort for the transparent pass.
//
// The main gather pass writes one 40-byte record per visible instance in
// compact-list order. Transparent blending needs back-to-front order, so this
// pass copies each transparent geometry's visible range into a separate gather
// buffer sorted by squared distance to the camera (far first). The transparent
// draw binds that buffer, and each command's baseInstance points at the
// geometry's block (transparentOffset[g]).
//
// One workgroup per transparent geometry. Counts above kMaxSort are copied in
// compact order (the caller reports them). The sort is a bitonic network over
// shared (key, source-index) pairs - 8 bytes per entry instead of the 44-byte
// full record - so the cap is 4096 records in 32 KB of shared memory. The
// network size is rounded up to the actual count, so small sets stay cheap.

struct GatherRecord {
    float q[4];
    float t[3];
    float scale;
    uint geometryId;
    uint instanceIndex;
};

layout(std430, binding = 0) readonly buffer Gather { GatherRecord gather[]; };
layout(std430, binding = 1) writeonly buffer Sorted { GatherRecord sorted[]; };
layout(std430, binding = 2) readonly buffer Counts { uint counts[]; };
layout(std430, binding = 3) readonly buffer GeomOffsets { uint geomOffset[]; };
layout(std430, binding = 4) readonly buffer TransOffsets { uint transOffset[]; };
layout(std430, binding = 5) readonly buffer Order { uint order[]; };

uniform vec3 uCameraPos;

const uint kMaxSort = 4096u;

// Sorted by key only; the records themselves stay in global memory and are
// written out through sIdx, which halves the shared cost per entry.
shared float sKey[kMaxSort];
shared uint sIdx[kMaxSort];

layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

void main() {
    const uint g = order[gl_WorkGroupID.x];
    const uint count = counts[g];
    const uint src = geomOffset[g];
    const uint dst = transOffset[g];
    const uint tid = gl_LocalInvocationID.x;
    const uint stride = gl_WorkGroupSize.x;

    if (count > kMaxSort) {
        for (uint i = tid; i < count; i += stride)
            sorted[dst + i] = gather[src + i];
        return;
    }

    // Network size: smallest power of two >= count (count <= kMaxSort).
    uint net = 1u;
    while (net < count) net <<= 1u;

    for (uint i = tid; i < net; i += stride) {
        if (i < count) {
            const vec3 d = vec3(gather[src + i].t[0], gather[src + i].t[1],
                               gather[src + i].t[2]) - uCameraPos;
            sKey[i] = dot(d, d);
            sIdx[i] = i;
        } else {
            sKey[i] = -1.0; // padding sorts behind every real instance
            sIdx[i] = 0u;
        }
    }
    barrier();

    // Bitonic sort, descending by squared distance.
    for (uint k = 2u; k <= net; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            for (uint i = tid; i < net; i += stride) {
                const uint ixj = i ^ j;
                if (ixj <= i) continue;
                const bool ascending = ((i & k) == 0u);
                const bool swap = ascending ? (sKey[i] < sKey[ixj])
                                            : (sKey[i] > sKey[ixj]);
                if (swap) {
                    const float tk = sKey[i];
                    sKey[i] = sKey[ixj];
                    sKey[ixj] = tk;
                    const uint ti = sIdx[i];
                    sIdx[i] = sIdx[ixj];
                    sIdx[ixj] = ti;
                }
            }
            barrier();
        }
    }

    for (uint i = tid; i < count; i += stride)
        sorted[dst + i] = gather[src + sIdx[i]];
}
