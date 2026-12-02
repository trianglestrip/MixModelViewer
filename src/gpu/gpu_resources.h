// GPU buffer layout and resource upload for the GPU-driven pipeline.
#pragma once

#include "fvm_format.h"
#include "gl_core.h"

#include <cstdint>
#include <vector>

namespace gpu {

// std430, 48 bytes. Mirrors fvm::Instance.
struct alignas(16) InstanceRecord
{
    float q[4];
    float t[3];
    float scale;
    uint32_t geometryId;
    uint32_t visible;
    uint32_t propertyId;
    uint32_t tileId;
};
static_assert(sizeof(InstanceRecord) == 48);

// std430, 20 bytes. DrawElementsIndirectCommand.
struct alignas(4) DrawElementsIndirectCommand
{
    uint32_t count;
    uint32_t instanceCount;
    uint32_t firstIndex;
    uint32_t baseVertex;
    uint32_t baseInstance;
};
static_assert(sizeof(DrawElementsIndirectCommand) == 20);

struct GeometryRecord
{
    uint32_t firstIndex;
    uint32_t count;
    uint32_t baseVertex;
    uint32_t padding;
    float min[3];
    float extent[3];
};

struct UploadedBuffers
{
    unsigned int vao = 0;
    unsigned int vbo = 0;
    unsigned int ebo = 0;
    unsigned int instanceSsbo = 0;
    unsigned int compactSsbo = 0;
    unsigned int countSsbo = 0;
    unsigned int commandSsbo = 0;
    unsigned int geometrySsbo = 0;
    unsigned int geomOffsetSsbo = 0;
    size_t geometryCount = 0;
    size_t instanceCount = 0;
    // Pristine command buffer used to reset instanceCount every frame.
    std::vector<DrawElementsIndirectCommand> initialCommands;

    void destroy(osg::GLExtensions* g);
};

bool upload(osg::GLExtensions* g, const fvm::Model& model,
            UploadedBuffers* out, std::string* error);

// Reset per-geometry counts AND indirect commands before each cull dispatch.
void clearCounts(osg::GLExtensions* g, const UploadedBuffers& buffers);

} // namespace gpu
