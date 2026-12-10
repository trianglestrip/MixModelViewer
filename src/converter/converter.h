#pragma once

// Shared types and entry points between the converter's mesh stage
// (converter_mesh.cpp: extract / condition / split / quantize / dedup) and
// the orchestration stage in main.cpp (instance build, tiles, write).

#include "fvm_format.h"
#include "instance_math.h"
#include "ufbx.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace tf { class Executor; }

struct RawMesh
{
    std::string name;
    std::vector<float> positions; // xyz per corner
    std::vector<float> normals;   // xyz per corner
    std::vector<float> uvs;       // uv per corner (optional, texture pipeline)
    std::vector<uint32_t> indices;
    std::vector<uint32_t> triColors; // RGBA8 per triangle (per-face material)
    std::vector<uint32_t> edges;  // feature edges: 2 local vertex indices per edge
    std::vector<uint32_t> triMaterial; // per-triangle material index (parallel to indices/3)
    int32_t materialIndex = -1;        // set when split by material (-1 = mixed/none)
    float min[3] = {0, 0, 0};
    float max[3] = {0, 0, 0};
    // Mesh-conditioning counters (round 7). The viewer enables backface
    // culling based on the aggregated numbers, so they must be reported.
    size_t degenerate = 0;
    size_t flipped = 0;
};


void finalizeMesh(RawMesh& dst);
std::vector<RawMesh> splitRawMesh(RawMesh src, size_t maxTris);
std::vector<RawMesh> splitByMaterial(RawMesh src);
void extractMesh(size_t meshIndex, const ufbx_mesh* src, RawMesh* dst);
void quantizeMesh(const RawMesh& raw, fvm::GeometryBuild* out, bool dedupVerts);
uint32_t materialColor(const ufbx_material* mat);

// World-space AABB of one instance: the 8 corners of the geometry's local AABB
// transformed by the instance quaternion/scale/translation. Shared by the
// instance builders in main.cpp and the tiling stage (converter_tile.cpp).
inline void expandInstanceAabb(const fvm::GeometryBuild& geom, const fvm::Instance& inst,
                               float outMin[3], float outMax[3])
{
    for (int corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {
            geom.min[0] + ((corner & 1) ? geom.extent[0] : 0.0f),
            geom.min[1] + ((corner & 2) ? geom.extent[1] : 0.0f),
            geom.min[2] + ((corner & 4) ? geom.extent[2] : 0.0f),
        };
        float w[3];
        fvm::transformInstancePoint(inst, p, w);
        for (int row = 0; row < 3; ++row)
        {
            outMin[row] = std::min(outMin[row], w[row]);
            outMax[row] = std::max(outMax[row], w[row]);
        }
    }
}

// Spatial Morton tiling (Stage 5 of the conversion): reorders instances,
// colors and properties into spatially coherent tiles, builds the tile AABBs
// and per-tile occlusion proxies. Returns false when the post-permutation
// self-check detects a broken instance/property pairing.
bool buildTiles(fvm::ModelBuild& model, size_t tileSize, bool autoTileSize,
                bool legacyMorton, tf::Executor& executor);
