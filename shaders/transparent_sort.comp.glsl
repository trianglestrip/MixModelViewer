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
//  - count <= kMaxSort: exact bitonic sort in shared memory over
//    (key, source index) pairs, 8 bytes per entry (kMaxSort = 4096, 32 KB).
//  - count >  kMaxSort: chunked merge sort in a per-geometry scratch block.
//    Each 4096-record chunk is bitonic-sorted in shared memory (ascending),
//    then pairwise merged with the Merge Path technique until one run
//    remains; the result is written back in reverse (far-to-near).
//    Distance keys live in a parallel key buffer, so the merge's binary
//    searches read 4 bytes per probe instead of the full 40-byte record.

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
// Per-geometry scratch for counts above kMaxSort: 2 * pow2(count) records
// (ping-pong merge buffers), indexed through scratchOffset[g].
layout(std430, binding = 6) buffer Scratch { GatherRecord scratch[]; };
layout(std430, binding = 7) readonly buffer ScratchOffsets { uint scratchOffset[]; };
// Parallel key buffer with the same layout as the record scratch.
layout(std430, binding = 8) buffer Keys { float keys[]; };

uniform vec3 uCameraPos;

const uint kMaxSort = 4096u;
const float kPadKey = 3.0e38; // padding sorts after every real instance

shared float sKey[kMaxSort];
shared uint sIdx[kMaxSort];

layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

float distSq(uint i) {
    const vec3 d = vec3(gather[i].t[0], gather[i].t[1], gather[i].t[2]) - uCameraPos;
    return dot(d, d);
}

// Ascending key of a scratch record. Padding (marked in geometryId) is +inf.
float keyOf(GatherRecord r) {
    if (r.geometryId == 0xFFFFFFFFu) return kPadKey;
    const vec3 d = vec3(r.t[0], r.t[1], r.t[2]) - uCameraPos;
    return dot(d, d);
}

// Bitonic sort of the shared arrays into ASCENDING order (net = pow2).
void bitonicSharedAscending(uint net) {
    const uint tid = gl_LocalInvocationID.x;
    const uint stride = gl_WorkGroupSize.x;
    for (uint k = 2u; k <= net; k <<= 1u) {
        for (uint j = k >> 1u; j > 0u; j >>= 1u) {
            for (uint i = tid; i < net; i += stride) {
                const uint ixj = i ^ j;
                if (ixj <= i) continue;
                const bool ascending = ((i & k) == 0u);
                const bool swap = ascending ? (sKey[i] > sKey[ixj])
                                            : (sKey[i] < sKey[ixj]);
                if (swap) {
                    const float tk = sKey[i]; sKey[i] = sKey[ixj]; sKey[ixj] = tk;
                    const uint ti = sIdx[i]; sIdx[i] = sIdx[ixj]; sIdx[ixj] = ti;
                }
            }
            barrier();
        }
    }
}

void main() {
    const uint g = order[gl_WorkGroupID.x];
    // Clamp to the geometry's capped slot capacity (see cull.comp.glsl).
    const uint count = min(counts[g], geomOffset[g + 1u] - geomOffset[g]);
    const uint src = geomOffset[g];
    const uint dst = transOffset[g];
    const uint tid = gl_LocalInvocationID.x;
    const uint stride = gl_WorkGroupSize.x;

    if (count <= kMaxSort) {
        // Exact far-to-near sort in shared memory (descending keys).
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

    // ---- count > kMaxSort: chunk sort + merge passes ----------------------
    const uint base = scratchOffset[g];
    uint net = 1u;
    while (net < count) net <<= 1u;

    // Load the block into buffer A (scratch[base]) with +inf padding, and the
    // matching distance keys.
    for (uint i = tid; i < net; i += stride) {
        if (i < count) {
            const GatherRecord r = gather[src + i];
            scratch[base + i] = r;
            keys[base + i] = keyOf(r);
        } else {
            GatherRecord pad;
            pad.q[0] = 0.0; pad.q[1] = 0.0; pad.q[2] = 0.0; pad.q[3] = 1.0;
            pad.t[0] = 0.0; pad.t[1] = 0.0; pad.t[2] = 0.0;
            pad.scale = 1.0;
            pad.geometryId = 0xFFFFFFFFu;
            pad.instanceIndex = 0u;
            scratch[base + i] = pad;
            keys[base + i] = kPadKey;
        }
    }
    barrier();

    // Sort each kMaxSort chunk ascending in shared memory. The write-back
    // goes to the OTHER buffer: an in-place permutation would let one thread
    // overwrite a record another thread has not read yet.
    for (uint chunk = 0; chunk < net; chunk += kMaxSort) {
        for (uint i = tid; i < kMaxSort; i += stride) {
            sKey[i] = keys[base + chunk + i];
            sIdx[i] = chunk + i;
        }
        barrier();
        bitonicSharedAscending(kMaxSort);
        for (uint i = tid; i < kMaxSort; i += stride) {
            scratch[base + net + chunk + i] = scratch[base + sIdx[i]];
            keys[base + net + chunk + i] = sKey[i];
        }
        barrier();
    }

    // Merge pairs of ascending runs: Merge Path (binary search on the key
    // buffer, 4 bytes per probe).
    bool srcIsA = false; // the chunk sort left the data in buffer B
    for (uint run = kMaxSort; run < net; run <<= 1u) {
        const uint srcOff = srcIsA ? 0u : net;
        const uint dstOff = srcIsA ? net : 0u;
        const uint pairLen = run << 1u;
        for (uint o = tid; o < net; o += stride) {
            const uint pairBase = (o / pairLen) * pairLen;
            const uint local = o - pairBase;
            const uint aBase = pairBase;
            const uint bBase = pairBase + run;
            if (local < run) {
                // Element from run A: place after A[0..a) and B elements < it.
                const float ka = keys[base + srcOff + aBase + local];
                uint lo = 0u, hi = run;
                while (lo < hi) {
                    const uint mid = (lo + hi) >> 1u;
                    if (keys[base + srcOff + bBase + mid] < ka) lo = mid + 1u;
                    else hi = mid;
                }
                const uint outIdx = dstOff + pairBase + local + lo;
                scratch[base + outIdx] = scratch[base + srcOff + aBase + local];
                keys[base + outIdx] = ka;
            } else {
                // Element from run B: place after B[0..b) and A elements <= it.
                const uint b = local - run;
                const float kb = keys[base + srcOff + bBase + b];
                uint lo = 0u, hi = run;
                while (lo < hi) {
                    const uint mid = (lo + hi) >> 1u;
                    if (keys[base + srcOff + aBase + mid] <= kb) lo = mid + 1u;
                    else hi = mid;
                }
                const uint outIdx = dstOff + pairBase + b + lo;
                scratch[base + outIdx] = scratch[base + srcOff + bBase + b];
                keys[base + outIdx] = kb;
            }
        }
        barrier();
        srcIsA = !srcIsA;
    }

    // Ascending result -> descending output (far first).
    const uint resOff = srcIsA ? 0u : net;
    for (uint i = tid; i < count; i += stride)
        sorted[dst + (count - 1u - i)] = scratch[base + resOff + i];
}
