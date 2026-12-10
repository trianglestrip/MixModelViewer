#version 460 core

// Builds the transparent draw command list in far-to-near geometry order.
//
// The cull pass writes one command per geometry at its geometry index; the
// transparent pass needs those commands sorted by distance instead. Copying
// them into a scratch buffer lets the whole transparent set go out as one
// multi-draw instead of one draw per geometry (hitos_hospital: ~120 -> 2).
// The order is uploaded only when the distance sort is rebuilt.

struct DrawElementsIndirectCommand {
    uint count;
    uint instanceCount;
    uint firstIndex;
    uint baseVertex;
    uint baseInstance;
};

layout(std430, binding = 0) readonly buffer Commands {
    DrawElementsIndirectCommand commands[];
};
layout(std430, binding = 1) readonly buffer Order {
    uint order[];
};
layout(std430, binding = 2) writeonly buffer Sorted {
    DrawElementsIndirectCommand sorted[];
};

uniform uint uCount;

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

void main() {
    const uint j = gl_GlobalInvocationID.x;
    if (j >= uCount) return;
    sorted[j] = commands[order[j]];
}
