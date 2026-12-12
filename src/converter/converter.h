#pragma once

// Shared types and entry points between the converter's mesh stage
// (converter_mesh.cpp: extract / condition / split / quantize / dedup) and
// the orchestration stage in main.cpp (instance build, tiles, write).

#include "fvm_format.h"
#include "instance_math.h"
#include "ufbx.h"

#include <algorithm>
#include <cstdint>
#include <map>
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
    // Watertight (every undirected edge appears exactly twice). Persisted as a
    // header flag when every geometry of the model is closed, so the viewer
    // can enable backface culling without guessing.
    bool closed = false;
};


void finalizeMesh(RawMesh& dst, bool fixOrientation = true);
std::vector<RawMesh> splitRawMesh(RawMesh src, size_t maxTris);
// Manifold-first split: connected components (shared positions) before the
// spatial split. minTris keeps tiny shells in one remainder piece; maxPieces
// caps the large components (0 = unlimited).
std::vector<RawMesh> splitByComponents(RawMesh src, size_t minTris, size_t maxPieces);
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

// One instance source: a mesh node paired with one geometry piece. The
// transform is the node's full geometry-to-world (rotation quaternion +
// uniform scale + translation), not just its translation.
struct InstanceSource
{
    uint32_t geometryId = 0;
    float t[3] = {0, 0, 0};
    // Full instance transform (Navisworks-style Flatten parity): rotation
    // quaternion + uniform scale extracted from the node's
    // geometry_to_world 3x3 part. The shader already reconstructs
    // R * (position * scale) + t, so non-translation transforms no longer
    // collapse to identity. Mirrored bases (negative determinant) cannot be
    // represented by a quaternion + uniform scale exactly; the code folds
    // the mirror into a negative scale (point reflection), which preserves
    // the determinant sign but distorts true plane mirrors - rare in CAD
    // content and reported through the non-uniform / mirror warnings.
    float q[4] = {0, 0, 0, 1};
    float scale = 1.0f;
    // Per-instance color (RGBA8, r low byte) from the node's first material.
    // White when the node has no material or --no-colors is set.
    uint32_t color = 0xffffffffu;
    std::string name;      // node name (property name / subtree selector)
    std::string nodePath;  // "Root/Child/..." path for hierarchy selection
    // Explicit source hierarchy chain (root -> leaf) from the ufbx parent
    // pointers. Unlike nodePath it is unambiguous even when a node name
    // contains the path separator, so the FVM scene graph is built from it.
    std::vector<std::string> nodeChain;
};

struct InstanceSourceStats
{
    size_t nodesWithMesh = 0;
    size_t rotatedNodes = 0;
    size_t mirroredNodes = 0;
    double maxQuatError = 0.0;
};

// Stage 3: walks the scene nodes in parallel chunks and produces one
// InstanceSource per geometry piece of every mesh node, in deterministic
// node order.
void collectInstanceSources(
    const ufbx_scene* scene,
    const std::map<const ufbx_mesh*, std::vector<uint32_t>>& meshToGeometry,
    const std::map<std::string, std::vector<uint32_t>>& nameToGeometry,
    const std::vector<fvm::GeometryBuild>& geometries,
    bool extractColors, tf::Executor& executor,
    std::vector<InstanceSource>& sources, InstanceSourceStats* stats);
