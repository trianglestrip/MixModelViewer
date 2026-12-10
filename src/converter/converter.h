#pragma once

// Shared types and entry points between the converter's mesh stage
// (converter_mesh.cpp: extract / condition / split / quantize / dedup) and
// the orchestration stage in main.cpp (instance build, tiles, write).

#include "fvm_format.h"
#include "ufbx.h"

#include <cstdint>
#include <string>
#include <vector>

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
