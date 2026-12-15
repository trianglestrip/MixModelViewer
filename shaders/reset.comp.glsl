#version 460 core

// Reset the cull outputs for one frame.
//
// The counts and the per-geometry instance counts must be zeroed before the
// cull shaders run. Doing that with glBufferSubData from the CPU would force
// the driver to wait for any in-flight draw that still reads the buffer,
// which shows up as a periodic frame-time spike. Doing it on the GPU keeps
// the reset inside the command stream, where ordering is guaranteed without
// a pipeline stall.
//
// Only the fields the cull shaders actually mutate are touched:
//   counts[g]                 -> visible count of geometry g
//   commands[g].instanceCount -> number of instances drawn for geometry g
// The tile-visibility flags are fully rewritten by every tile pass
// (tile_cull.comp.glsl and hiz_test.comp.glsl both write one entry per tile),
// so zeroing them here would only destroy a mask the static-viewpoint cache
// wants to reuse. The remaining command fields (count, firstIndex, baseVertex,
// baseInstance) are immutable, so they survive the ring-buffer reuse untouched
// and no pristine copy of the command buffer is needed.

struct DrawCommand {
    uint count;
    uint instanceCount;
    uint firstIndex;
    uint baseVertex;
    uint baseInstance;
};

layout(std430, binding = 0) writeonly buffer Counts {
    uint counts[];
};
layout(std430, binding = 1) buffer Commands {
    DrawCommand commands[];
};
layout(std430, binding = 9) writeonly buffer LodCounts {
    uint lodCounts[];
};
// Post-cull visible instance count per tile (coverage feedback).
layout(std430, binding = 18) writeonly buffer TileDrawn {
    uint tileDrawn[];
};
// Shared proxy list (interaction LOD degrade): only the count at element 0
// is mutated by the cull pass, so only that word needs clearing.
layout(std430, binding = 10) writeonly buffer ProxyList {
    uint proxy[];
};
layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint i = gl_GlobalInvocationID.x;

    if (i < counts.length()) {
        counts[i] = 0u;
    }

    // One geometry per thread: the command array has exactly as many
    // elements as the count array, so a single index covers both.
    if (i < commands.length()) {
        commands[i].instanceCount = 0u;
    }

    // The tile visibility flags are NOT cleared here: both tile passes write
    // every entry, and a static viewpoint reuses the previous frame's mask.

    if (i < lodCounts.length()) {
        lodCounts[i] = 0u;
    }

    if (i < tileDrawn.length()) {
        tileDrawn[i] = 0u;
    }

    // Proxy list count (element 0). Thread 0 of the dispatch clears it;
    // the launch always covers at least one thread.
    if (i == 0u) {
        proxy[0] = 0u;
    }
}
