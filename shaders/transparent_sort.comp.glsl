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
// One workgroup per transparent geometry.
//  - count <= kMaxSort: exact bitonic sort in shared memory.
//  - count >  kMaxSort: the nearest kMaxSort records are selected (256-bin
//    distance histogram + threshold), sorted exactly, and written AFTER the
//    remaining records, which keep compact order. The far part is drawn first
//    and the near part - where blending artifacts are visible - is ordered.
// The sort network works on (key, source index) pairs, 8 bytes per entry, so
// kMaxSort = 4096 fits in 32 KB of shared memory.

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
const uint kBins = 256u;

shared float sKey[kMaxSort];
shared uint sIdx[kMaxSort];
shared uint sBins[kBins];
shared uint sMinBits;
shared uint sMaxBits;
shared uint sThreshold;
shared uint sNearCount;
shared uint sFrontCount;

layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

float distSq(uint i) {
    const vec3 d = vec3(gather[i].t[0], gather[i].t[1], gather[i].t[2]) - uCameraPos;
    return dot(d, d);
}

void main() {
    const uint g = order[gl_WorkGroupID.x];
    const uint count = counts[g];
    const uint src = geomOffset[g];
    const uint dst = transOffset[g];
    const uint tid = gl_LocalInvocationID.x;
    const uint stride = gl_WorkGroupSize.x;

    if (count <= kMaxSort) {
        // Network size: smallest power of two >= count.
        uint net = 1u;
        while (net < count) net <<= 1u;
        for (uint i = tid; i < net; i += stride) {
            if (i < count) {
                sKey[i] = distSq(src + i);
                sIdx[i] = i;
            } else {
                sKey[i] = -1.0; // padding sorts behind every real instance
                sIdx[i] = 0u;
            }
        }
        barrier();
        for (uint k = 2u; k <= net; k <<= 1u) {
            for (uint j = k >> 1u; j > 0u; j >>= 1u) {
                for (uint i = tid; i < net; i += stride) {
                    const uint ixj = i ^ j;
                    if (ixj <= i) continue;
                    const bool ascending = ((i & k) == 0u);
                    const bool swap = ascending ? (sKey[i] < sKey[ixj])
                                                : (sKey[i] > sKey[ixj]);
                    if (swap) {
                        const float tk = sKey[i]; sKey[i] = sKey[ixj]; sKey[ixj] = tk;
                        const uint ti = sIdx[i]; sIdx[i] = sIdx[ixj]; sIdx[ixj] = ti;
                    }
                }
                barrier();
            }
        }
        for (uint i = tid; i < count; i += stride)
            sorted[dst + i] = gather[src + sIdx[i]];
        return;
    }

    // ---- count > kMaxSort ----------------------------------------------
    if (tid == 0u) {
        sMinBits = 0xffffffffu;
        sMaxBits = 0u;
        sNearCount = 0u;
        sFrontCount = 0u;
        sThreshold = 0u;
    }
    for (uint b = tid; b < kBins; b += stride) sBins[b] = 0u;
    barrier();

    // Non-negative float bits compare like the floats, so atomicMin/Max on
    // the bit patterns gives the distance range without float atomics.
    for (uint i = tid; i < count; i += stride) {
        const uint bits = floatBitsToUint(distSq(src + i));
        atomicMin(sMinBits, bits);
        atomicMax(sMaxBits, bits);
    }
    barrier();
    const float minD = uintBitsToFloat(sMinBits);
    const float maxD = uintBitsToFloat(sMaxBits);
    const float range = maxD - minD;

    for (uint i = tid; i < count; i += stride) {
        const float d = distSq(src + i);
        uint bin = 0u;
        if (range > 0.0) bin = uint((d - minD) / range * float(kBins - 1u));
        atomicAdd(sBins[min(bin, kBins - 1u)], 1u);
    }
    barrier();

    // Threshold: the nearest bin where the cumulative count reaches
    // kMaxSort. Everything in bins <= threshold is a near candidate.
    if (tid == 0u) {
        uint cumulative = 0u;
        uint b = 0u;
        for (; b < kBins; ++b) {
            cumulative += sBins[b];
            if (cumulative >= kMaxSort) break;
        }
        sThreshold = min(b, kBins - 1u);
    }
    barrier();

    for (uint i = tid; i < count; i += stride) {
        const float d = distSq(src + i);
        uint bin = 0u;
        if (range > 0.0) bin = uint((d - minD) / range * float(kBins - 1u));
        bool near = (min(bin, kBins - 1u) <= sThreshold);
        if (near) {
            const uint slot = atomicAdd(sNearCount, 1u);
            if (slot < kMaxSort) { sKey[slot] = d; sIdx[slot] = i; near = true; }
            else near = false; // tie overflow: treated as far
        }
        if (!near) {
            const uint f = atomicAdd(sFrontCount, 1u);
            sorted[dst + f] = gather[src + i];
        }
    }
    barrier();

    const uint nearCount = min(sNearCount, kMaxSort);
    uint net = 1u;
    while (net < nearCount) net <<= 1u;
    for (uint i = tid; i < net; i += stride)
        if (i >= nearCount) sKey[i] = -1.0;
    barrier();

    for (uint k = 2u; k <= net; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            for (uint i = tid; i < net; i += stride) {
                const uint ixj = i ^ j;
                if (ixj <= i) continue;
                const bool ascending = ((i & k) == 0u);
                const bool swap = ascending ? (sKey[i] < sKey[ixj])
                                            : (sKey[i] > sKey[ixj]);
                if (swap) {
                    const float tk = sKey[i]; sKey[i] = sKey[ixj]; sKey[ixj] = tk;
                    const uint ti = sIdx[i]; sIdx[i] = sIdx[ixj]; sIdx[ixj] = ti;
                }
            }
            barrier();
        }
    }
    for (uint i = tid; i < nearCount; i += stride)
        sorted[dst + sFrontCount + i] = gather[src + sIdx[i]];
}
