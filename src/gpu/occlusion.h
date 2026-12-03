// CPU-side software occlusion culling (PARITY_ROADMAP 4.3, Navisworks-style).
//
// Replaces the GPU tile-pass (phase 1) with a CPU pass that computes a tile
// visibility mask from BOTH the frustum test and a software-rasterized
// depth test:
//
//   - Tiles are visited near-to-far (ascending distance from the camera to
//     the tile center, matching Navisworks' cascade order).
//   - A tile is first tested against the frustum (p-vertex, same semantics
//     as the GPU pass).
//   - Surviving tiles are projected to a low-resolution depth buffer
//     (160x90 float32, ~57 KB). Twelve conservative triangles (the AABB's
//     six faces) are rasterized in a single pass that both decides and
//     records: pixels where the box is in front of the recorded far depth
//     keep the tile alive and receive the box's far depth; a tile whose
//     every covered pixel is behind recorded geometry writes nothing and is
//     dropped as occluded.
//
// Conservativeness: the mask may only ever claim a tile INVISIBLE when every
// sampled pixel of the tile's own AABB surface is behind already-recorded
// geometry. Rasterization inflates the edge functions by half a pixel and
// writes the per-triangle far depth, so sampling artifacts can only ever
// err on the side of keeping tiles visible. A wrongly invisible tile would
// pop, a wrongly visible one only costs draw work.
//
// The resulting mask is uploaded into the existing tileVisibleSsbo
// (Pipeline::setExternalTileMask) and the GPU tile dispatch is skipped, so
// the cull shader and the draw path are unchanged.
#pragma once

#include "fvm_format.h"

#include <cstdint>
#include <vector>

namespace gpu {

class OcclusionCuller
{
public:
    explicit OcclusionCuller(const fvm::Model& model);

    void resize(int width, int height);

    // Computes the per-tile visibility mask for one frame. Returns the
    // number of tiles that survived frustum + occlusion testing.
    uint32_t compute(const float viewProj[16], const float frustum[24],
                     const float eye[3]);

    // The mask, one uint32 per tile (1 = visible). Valid after compute().
    const std::vector<uint32_t>& mask() const { return _mask; }

    // CPU cost of the last compute() call, in milliseconds.
    double lastCpuMs() const { return _lastCpuMs; }

private:
    struct ProjectedTile
    {
        float sx[8]; // screen x per corner
        float sy[8];
        float sz[8]; // NDC z in [0, 1]
        float zMin;
        float zMax;
        int minX, minY, maxX, maxY; // screen bounding box, clipped
        bool onScreen;
    };

    bool projectTile(size_t tileIndex, const float viewProj[16], ProjectedTile* out) const;
    // Single-pass conservative rasterization of one tile's 12 AABB
    // triangles. write == true records the far depth at every pixel where
    // the box is in front of it (a fully occluded tile writes nothing);
    // write == false is a read-only probe that stops at the first unoccluded
    // pixel. Returns the number of unoccluded covered pixels.
    uint32_t rasterizeTile(const ProjectedTile& tile, bool write);

    const fvm::Model& _model;
    int _width = 160;
    int _height = 90;
    std::vector<float> _depth;
    std::vector<uint32_t> _mask;
    std::vector<uint32_t> _order;     // tile indices sorted near-to-far
    std::vector<float> _orderDist;    // scratch distances for sorting
    double _lastCpuMs = 0.0;
};

} // namespace gpu
