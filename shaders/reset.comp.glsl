#version 460 core

// Reset the cull outputs for one frame.
//
// The counts and the per-geometry instance counts must be zeroed before the
// cull shader runs. Doing that with glBufferSubData from the CPU would force
// the driver to wait for any in-flight draw that still reads the buffer,
// which shows up as a periodic frame-time spike. Doing it on the GPU keeps
// the reset inside the command stream, where ordering is guaranteed without
// a pipeline stall.
//
// Only the fields the cull shader actually mutates are touched:
//   counts[g]                 -> visible count of geometry g
//   commands[g].instanceCount -> number of instances drawn for geometry g
// The remaining command fields (count, firstIndex, baseVertex, baseInstance)
// are immutable, so they survive the ring-buffer reuse untouched and no
// pristine copy of the command buffer is needed.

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
}
