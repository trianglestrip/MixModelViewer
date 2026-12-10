// Vertex / triangle accounting for the viewer's Statistics panel, extracted
// from main.cpp. Three figures per metric, because they answer different
// questions:
//   geom*      - what the source meshes contain (unique geometry after the
//                converter's dedup). This is what the FBX actually stores.
//   instanced* - every instance unwrapped: the naive per-instance cost, i.e.
//                what fbx_viewer would bake into its float32 VBO.
//   drawn*     - instances the GPU submitted THIS frame, after tile/frustum
//                culling and progressive activation (from the cull readback).
#pragma once

#include "fvm_format.h"

#include <cstdint>
#include <string>
#include <vector>

struct ModelStats
{
    uint64_t geomVertices = 0;
    uint64_t geomTriangles = 0;
    uint64_t instancedVertices = 0;
    uint64_t instancedTriangles = 0;
    std::vector<uint64_t> verticesPerGeometry;
    std::vector<uint64_t> trianglesPerGeometry;
};

// Thousands separators: at 10M instances the vertex counts run into the
// hundreds of millions and unformatted digits are unreadable in the HUD.
inline std::string formatCount(uint64_t value)
{
    const std::string digits = std::to_string(value);
    std::string out;
    out.reserve(digits.size() + digits.size() / 3);
    const size_t lead = digits.size() % 3 == 0 ? 3 : digits.size() % 3;
    for (size_t i = 0; i < digits.size(); ++i)
    {
        if (i == lead || (i > lead && (i - lead) % 3 == 0))
            out.push_back(',');
        out.push_back(digits[i]);
    }
    return out;
}

inline ModelStats computeModelStats(const fvm::Model& model)
{
    ModelStats stats;
    const size_t geometryCount = model.geometryCount();
    stats.verticesPerGeometry.resize(geometryCount);
    stats.trianglesPerGeometry.resize(geometryCount);

    for (size_t g = 0; g < geometryCount; ++g)
    {
        const fvm::GeometryView view = model.geometry(g);
        stats.verticesPerGeometry[g] = view.positionCount;
        stats.trianglesPerGeometry[g] = view.indexCount / 3;
        stats.geomVertices += view.positionCount;
        stats.geomTriangles += view.indexCount / 3;
    }

    // One pass over the instance array: 10M instances cost ~20 ms, which is
    // paid once per load, not per frame.
    const fvm::Instance* instances = model.instanceData();
    for (size_t i = 0; i < model.instanceCount(); ++i)
    {
        const uint32_t g = instances[i].geometryId;
        if (g >= geometryCount) continue;
        stats.instancedVertices += stats.verticesPerGeometry[g];
        stats.instancedTriangles += stats.trianglesPerGeometry[g];
    }
    return stats;
}
