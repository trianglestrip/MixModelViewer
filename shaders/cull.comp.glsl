#version 460 core

// One thread per instance. Frustum + visibility + tile culling, then append
// the surviving instance index to its geometry's compact draw list.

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

uniform vec4 uFrustum[6];
uniform uint uDisableFrustum;
uniform uint uActiveTileCount;
uniform uint uTileActivation[256];

layout(local_size_x = 128, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(instances.length())) return;

    InstanceRecord inst = instances[i];
    if (inst.visible == 0u) return;
    if (inst.tileId >= uActiveTileCount) return;
    if (inst.tileId < 256u && uTileActivation[inst.tileId] == 0u) return;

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
    uint slot = atomicAdd(counts[g], 1u);
    visibleIndex[geomOffset[g] + slot] = i;

    // atomicMax avoids the write-after-write race that a plain assignment
    // would have when several workgroups finish at different times.
    atomicMax(commands[g].instanceCount, slot + 1u);
}
