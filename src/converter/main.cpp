// fbx2fvm: convert FBX to FVM v2 using ufbx + TaskFlow.
// Produces unique geometries plus a flat instance list, so that large scenes
// (310k instances) share geometry and stay compact.
//
// Usage: fbx2fvm <input.fbx> <output.fvm> [--instances <count>]

#include "fvm_format.h"
#include "taskflow/taskflow.hpp"
#include "ufbx.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace {

struct RawMesh
{
    std::string name;
    std::vector<float> positions; // xyz per corner
    std::vector<float> normals;   // xyz per corner
    std::vector<uint32_t> indices;
    float min[3] = {0, 0, 0};
    float max[3] = {0, 0, 0};
};

ufbx_vec3 getPosition(const ufbx_mesh* mesh, uint32_t index)
{
    if (mesh->vertex_position.exists && mesh->vertex_position.indices.count > index)
        return mesh->vertex_position.values[mesh->vertex_position.indices[index]];
    if (mesh->vertex_indices.count > index)
        return mesh->vertices[mesh->vertex_indices[index]];
    return ufbx_vec3{0, 0, 0};
}

ufbx_vec3 getNormal(const ufbx_mesh* mesh, uint32_t faceIndex, uint32_t corner)
{
    if (mesh->vertex_normal.exists && mesh->vertex_normal.indices.count > corner)
        return mesh->vertex_normal.values[mesh->vertex_normal.indices[corner]];
    const ufbx_face face = mesh->faces[faceIndex];
    if (face.num_indices >= 3)
    {
        const ufbx_vec3 a = getPosition(mesh, mesh->vertex_indices[face.index_begin]);
        const ufbx_vec3 b = getPosition(mesh, mesh->vertex_indices[face.index_begin + 1]);
        const ufbx_vec3 c = getPosition(mesh, mesh->vertex_indices[face.index_begin + 2]);
        float ux = static_cast<float>(b.x - a.x), uy = static_cast<float>(b.y - a.y), uz = static_cast<float>(b.z - a.z);
        float vx = static_cast<float>(c.x - a.x), vy = static_cast<float>(c.y - a.y), vz = static_cast<float>(c.z - a.z);
        float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len > 1e-8f) { nx /= len; ny /= len; nz /= len; }
        return ufbx_vec3{nx, ny, nz};
    }
    return ufbx_vec3{0, 1, 0};
}

bool extractMesh(size_t meshIndex, const ufbx_mesh* src, RawMesh* dst)
{
    std::printf("[fbx2fvm] mesh %zu: indices=%zu vertices=%zu faces=%zu tris=%zu\n",
                meshIndex, src ? src->num_indices : 0,
                src ? src->num_vertices : 0,
                src ? src->faces.count : 0,
                src ? src->num_triangles : 0);
    if (!src || src->num_indices == 0 || src->num_vertices == 0) return false;

    dst->name = std::string(src->name.data, src->name.length);
    if (dst->name.empty()) dst->name = "geometry_" + std::to_string(meshIndex);
    dst->min[0] = dst->min[1] = dst->min[2] = 1e30f;
    dst->max[0] = dst->max[1] = dst->max[2] = -1e30f;

    std::vector<uint32_t> triangles(256);
    for (size_t f = 0; f < src->faces.count; ++f)
    {
        const ufbx_face face = src->faces[f];
        if (face.num_indices < 3) continue;
        const size_t needed = (face.num_indices - 2) * 3;
        if (triangles.size() < needed) triangles.resize(needed);
        const uint32_t emitted = ufbx_triangulate_face(triangles.data(), triangles.size(), src, face);
        if (static_cast<size_t>(emitted) < 3)
        {
            // Fallback: fan triangulation using raw face indices.
            for (uint32_t k = 1; k + 1 < face.num_indices; ++k)
            {
                triangles[(k - 1) * 3 + 0] = src->vertex_indices[face.index_begin];
                triangles[(k - 1) * 3 + 1] = src->vertex_indices[face.index_begin + k];
                triangles[(k - 1) * 3 + 2] = src->vertex_indices[face.index_begin + k + 1];
            }
        }
        const uint32_t used = emitted >= 3 ? emitted : (face.num_indices - 2) * 3;
        for (uint32_t t = 0; t + 2 < used; t += 3)
        {
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t sourceIndex = src->vertex_indices[triangles[t + k]];
                const ufbx_vec3 p = getPosition(src, sourceIndex);
                const ufbx_vec3 n = getNormal(src, sourceIndex, triangles[t + k]);
                const float px = static_cast<float>(p.x), py = static_cast<float>(p.y), pz = static_cast<float>(p.z);
                dst->positions.push_back(px);
                dst->positions.push_back(py);
                dst->positions.push_back(pz);
                dst->normals.push_back(static_cast<float>(n.x));
                dst->normals.push_back(static_cast<float>(n.y));
                dst->normals.push_back(static_cast<float>(n.z));
                dst->indices.push_back(static_cast<uint32_t>(dst->positions.size() / 3 - 1));
                dst->min[0] = std::min(dst->min[0], px);
                dst->min[1] = std::min(dst->min[1], py);
                dst->min[2] = std::min(dst->min[2], pz);
                dst->max[0] = std::max(dst->max[0], px);
                dst->max[1] = std::max(dst->max[1], py);
                dst->max[2] = std::max(dst->max[2], pz);
            }
        }
    }
    return !dst->indices.empty();
}

int16_t quantize(float value, float minValue, float extent)
{
    if (extent <= 0.0f) return -16384;
    const float n = (value - minValue) / extent;
    return static_cast<int16_t>(std::lround(std::max(-1.0f, std::min(1.0f, n)) * 16383.0f) - 16384);
}

int8_t octComponent(float value)
{
    return static_cast<int8_t>(std::lround(std::max(-1.0f, std::min(1.0f, value)) * 127.0f));
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "Usage: fbx2fvm <input.fbx> <output.fvm> [--instances <count>]\n");
        return 1;
    }
    const std::string input = argv[1];
    const std::string output = argv[2];
    size_t requestedInstances = 0;
    for (int i = 3; i + 1 < argc; ++i)
    {
        if (std::string(argv[i]) == "--instances") requestedInstances = std::strtoull(argv[i + 1], nullptr, 10);
    }

    const auto t0 = std::chrono::high_resolution_clock::now();

    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.ignore_animation = true;
    opts.ignore_embedded = true;
    opts.ignore_missing_external_files = true;
    ufbx_error error;
    ufbx_scene* scene = ufbx_load_file(input.c_str(), &opts, &error);
    if (!scene)
    {
        std::fprintf(stderr, "[fbx2fvm] FBX load failed: %s\n",
                     error.description.data ? error.description.data : "unknown");
        return 2;
    }
    std::printf("[fbx2fvm] scene: meshes=%zu nodes=%zu\n",
                scene->meshes.count, scene->nodes.count);
    const auto t1 = std::chrono::high_resolution_clock::now();

    std::vector<RawMesh> raw(scene->meshes.count);
    tf::Executor executor;
    tf::Taskflow taskflow;
    std::vector<tf::Task> tasks;
    for (size_t i = 0; i < scene->meshes.count; ++i)
    {
        tasks.push_back(taskflow.emplace([&, i]() { extractMesh(i, scene->meshes[i], &raw[i]); }));
    }
    for (size_t i = 1; i < tasks.size(); ++i) tasks[i - 1].precede(tasks[i]);
    executor.run(taskflow).wait();

    fvm::Model model;
    model.header.min[0] = model.header.min[1] = model.header.min[2] = 1e30f;
    model.header.max[0] = model.header.max[1] = model.header.max[2] = -1e30f;

    std::vector<size_t> validRawIndices;
    for (size_t i = 0; i < raw.size(); ++i)
    {
        if (raw[i].indices.empty()) continue;
        validRawIndices.push_back(i);
        fvm::Geometry geom;
        geom.name = raw[i].name;
        const size_t vertexCount = raw[i].positions.size() / 3;
        for (int c = 0; c < 3; ++c) { geom.min[c] = raw[i].min[c]; geom.extent[c] = raw[i].max[c] - raw[i].min[c]; }
        geom.positions.resize(vertexCount * 3);
        geom.normals.resize(vertexCount * 2);
        for (size_t v = 0; v < vertexCount; ++v)
        {
            for (int c = 0; c < 3; ++c)
                geom.positions[v * 3 + c] = quantize(raw[i].positions[v * 3 + c], geom.min[c], geom.extent[c]);
            const float nx = raw[i].normals[v * 3 + 0];
            const float ny = raw[i].normals[v * 3 + 1];
            const float nz = raw[i].normals[v * 3 + 2];
            const float denom = std::fabs(nx) + std::fabs(ny) + std::fabs(nz) + 1e-8f;
            const float x = nx / denom, y = ny / denom;
            if (nz >= 0.0f)
            {
                geom.normals[v * 2 + 0] = octComponent(x);
                geom.normals[v * 2 + 1] = octComponent(y);
            }
            else
            {
                geom.normals[v * 2 + 0] = octComponent((1.0f - std::fabs(y)) * (x >= 0 ? 1 : -1));
                geom.normals[v * 2 + 1] = octComponent((1.0f - std::fabs(x)) * (y >= 0 ? 1 : -1));
            }
        }
        geom.indices = std::move(raw[i].indices);
        model.geometries.push_back(std::move(geom));
    }

    // Build instances: one native instance per FBX node that references a mesh.
    struct InstanceSource { uint32_t geometryId; float t[3]; };

    // Map ufbx mesh pointers to the geometry indices we just wrote. Name
    // matching is unreliable for generated/duplicated FBX meshes.
    std::map<const ufbx_mesh*, uint32_t> meshToGeometry;
    std::map<std::string, uint32_t> nameToGeometry;
    for (uint32_t g = 0; g < validRawIndices.size(); ++g)
    {
        const size_t i = validRawIndices[g];
        meshToGeometry[scene->meshes[i]] = g;
        nameToGeometry[model.geometries[g].name] = g;
    }

    std::vector<InstanceSource> sources;
    size_t nodesWithMesh = 0;
    for (size_t n = 0; n < scene->nodes.count; ++n)
    {
        const ufbx_node* node = scene->nodes[n];
        if (!node->mesh) continue;
        ++nodesWithMesh;
        uint32_t gid = 0;
        const auto meshIt = meshToGeometry.find(node->mesh);
        if (meshIt != meshToGeometry.end())
        {
            gid = meshIt->second;
        }
        else
        {
            const std::string nodeMeshName(node->mesh->name.data, node->mesh->name.length);
            const auto nameIt = nameToGeometry.find(nodeMeshName);
            if (nameIt == nameToGeometry.end()) continue;
            gid = nameIt->second;
        }
        InstanceSource src{};
        src.geometryId = gid;
        src.t[0] = static_cast<float>(node->geometry_to_world.cols[3].x);
        src.t[1] = static_cast<float>(node->geometry_to_world.cols[3].y);
        src.t[2] = static_cast<float>(node->geometry_to_world.cols[3].z);
        sources.push_back(src);
    }
    std::printf("[fbx2fvm] nodes with mesh=%zu mapped sources=%zu\n",
                nodesWithMesh, sources.size());
    if (sources.empty() && !model.geometries.empty())
    {
        InstanceSource src{};
        src.geometryId = 0;
        src.t[0] = src.t[1] = src.t[2] = 0.0f;
        sources.push_back(src);
    }

    const size_t instanceTotal = requestedInstances > 0 ? requestedInstances : sources.size();
    model.instances.resize(instanceTotal);
    for (size_t i = 0; i < instanceTotal; ++i)
    {
        const InstanceSource& src = sources[i % sources.size()];
        fvm::Instance& inst = model.instances[i];
        inst.geometryId = src.geometryId;
        inst.t[0] = src.t[0];
        inst.t[1] = src.t[1];
        inst.t[2] = src.t[2];
        inst.propertyId = static_cast<uint32_t>(model.properties.size());
        inst.tileId = static_cast<uint32_t>(i / 4096);

        fvm::PropertyRecord prop;
        prop.name = "instance_" + std::to_string(i);
        prop.values["source_mesh"] = model.geometries[src.geometryId].name;
        prop.values["tile"] = std::to_string(inst.tileId);
        model.properties.push_back(std::move(prop));

        model.header.min[0] = std::min(model.header.min[0], src.t[0]);
        model.header.min[1] = std::min(model.header.min[1], src.t[1]);
        model.header.min[2] = std::min(model.header.min[2], src.t[2]);
        model.header.max[0] = std::max(model.header.max[0], src.t[0]);
        model.header.max[1] = std::max(model.header.max[1], src.t[1]);
        model.header.max[2] = std::max(model.header.max[2], src.t[2]);
    }
    ufbx_free_scene(scene);

    model.header.geometryCount = static_cast<uint32_t>(model.geometries.size());
    model.header.instanceCount = static_cast<uint32_t>(model.instances.size());
    model.header.propertyCount = static_cast<uint32_t>(model.properties.size());

    std::string errorText;
    if (!fvm::writeModel(output, model, &errorText))
    {
        std::fprintf(stderr, "[fbx2fvm] write failed: %s\n", errorText.c_str());
        return 3;
    }

    const auto t2 = std::chrono::high_resolution_clock::now();
    std::printf("[fbx2fvm] geometries=%zu instances=%zu properties=%zu\n",
                model.geometries.size(), model.instances.size(), model.properties.size());
    std::printf("[fbx2fvm] load=%.1f ms convert=%.1f ms -> %s\n",
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count(),
                output.c_str());
    return 0;
}
