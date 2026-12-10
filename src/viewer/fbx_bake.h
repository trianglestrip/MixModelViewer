// FBX parse + world-space bake for fbx_viewer.
//
// One pass over the node list, no dedup: every node with a mesh gets its own
// copy of the triangulated geometry, transformed to world space. This mirrors
// what the converter's instance stage builds, minus the geometry sharing that
// makes FVM compact.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// 16 bytes, the stride glMultiDrawArraysIndirect(GL_TRIANGLES, ...) expects
// from the bound GL_DRAW_INDIRECT_BUFFER.
struct DrawArraysIndirectCommand
{
    uint32_t count;
    uint32_t instanceCount;
    uint32_t first;
    uint32_t baseInstance;
};

namespace viewer {

// Everything the render loop needs from one FBX file, in the exact form it
// uploads: an interleaved 48 B/vertex array (position, normal, RGBA color,
// roughness, metalness) and one indirect draw command per baked instance.
struct BakedScene
{
    std::vector<float> interleaved;
    std::vector<DrawArraysIndirectCommand> commands;
    float boundsMin[3] = {1e30f, 1e30f, 1e30f};
    float boundsMax[3] = {-1e30f, -1e30f, -1e30f};
    size_t vertices = 0;
    bool hasTransparency = false;
    double parseMs = 0.0;
    double bakeMs = 0.0;
};

// Parses `path` and refills `out` with the baked geometry. `requestedInstances`
// > 0 replicates the source nodes in order (synthetic stress scenes); 0 keeps
// one instance per source mesh. On failure `out` is left untouched for the
// caller to keep drawing the previous scene, and *error (when given) gets a
// human-readable reason.
bool bakeFbx(const std::string& path, size_t requestedInstances,
             BakedScene* out, std::string* error);

} // namespace viewer
