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
// compact order: sorting huge transparent sets on the GPU is not worth the
// frame cost yet, and the common case (car glass, windows) is far below the
// cap. The sort is a bitonic network over 512 shared records (20 KB).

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

const uint kMaxSort = 512u;

shared GatherRecord sRec[kMaxSort];
shared float sKey[kMaxSort];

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

    for (uint i = tid; i < kMaxSort; i += stride) {
        if (i < count) {
            sRec[i] = gather[src + i];
            const vec3 d = vec3(sRec[i].t[0], sRec[i].t[1], sRec[i].t[2]) - uCameraPos;
            sKey[i] = dot(d, d);
        } else {
            sKey[i] = -1.0; // padding sorts behind every real instance
        }
    }
    barrier();

    // Bitonic sort, descending by squared distance.
    for (uint k = 2u; k <= kMaxSort; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            for (uint i = tid; i < kMaxSort; i += stride) {
                const uint ixj = i ^ j;
                if (ixj <= i) continue;
                const bool ascending = ((i & k) == 0u);
                const bool swap = ascending ? (sKey[i] < sKey[ixj])
                                            : (sKey[i] > sKey[ixj]);
                if (swap) {
                    const float tk = sKey[i];
                    sKey[i] = sKey[ixj];
                    sKey[ixj] = tk;
                    const GatherRecord tr = sRec[i];
                    sRec[i] = sRec[ixj];
                    sRec[ixj] = tr;
                }
            }
            barrier();
        }
    }

    for (uint i = tid; i < count; i += stride)
        sorted[dst + i] = sRec[i];
}
