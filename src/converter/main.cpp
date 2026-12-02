// fbx2fvm: convert FBX to FVM v3 using ufbx + Taskflow.
//
// Produces unique geometries plus a flat instance list, so that large scenes
// (310k instances) share geometry and stay compact.
//
// Parallelism: the three expensive stages - mesh extraction, quantization
// and instance/property generation - are executed as Taskflow task graphs on
// a shared executor. Each stage is embarrassingly parallel over its own
// index space; the merge into the final arrays happens on the main thread
// after the graph joins.
//
// Usage: fbx2fvm <input.fbx> <output.fvm> [--instances <count>] [--threads <n>]

#include "fvm_format.h"
#include "taskflow/taskflow.hpp"
#include "ufbx.h"
#include "ufbx_thread_pool.h"

#include <algorithm>
#include <atomic>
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

void extractMesh(size_t meshIndex, const ufbx_mesh* src, RawMesh* dst)
{
    if (!src || src->num_indices == 0 || src->num_vertices == 0) return;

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

// Quantize one mesh into the compressed representation. Runs on the Taskflow
// pool, one task per mesh.
void quantizeMesh(const RawMesh& raw, fvm::GeometryBuild* out)
{
    out->name = raw.name;
    const size_t vertexCount = raw.positions.size() / 3;
    for (int c = 0; c < 3; ++c)
    {
        out->min[c] = raw.min[c];
        out->extent[c] = raw.max[c] - raw.min[c];
    }
    out->positions.resize(vertexCount * 3);
    out->normals.resize(vertexCount * 2);
    for (size_t v = 0; v < vertexCount; ++v)
    {
        for (int c = 0; c < 3; ++c)
            out->positions[v * 3 + c] = quantize(raw.positions[v * 3 + c], out->min[c], out->extent[c]);
        const float nx = raw.normals[v * 3 + 0];
        const float ny = raw.normals[v * 3 + 1];
        const float nz = raw.normals[v * 3 + 2];
        const float denom = std::fabs(nx) + std::fabs(ny) + std::fabs(nz) + 1e-8f;
        const float x = nx / denom, y = ny / denom;
        if (nz >= 0.0f)
        {
            out->normals[v * 2 + 0] = octComponent(x);
            out->normals[v * 2 + 1] = octComponent(y);
        }
        else
        {
            out->normals[v * 2 + 0] = octComponent((1.0f - std::fabs(y)) * (x >= 0 ? 1 : -1));
            out->normals[v * 2 + 1] = octComponent((1.0f - std::fabs(x)) * (y >= 0 ? 1 : -1));
        }
    }
    out->indices = raw.indices;
}

struct InstanceSource
{
    uint32_t geometryId = 0;
    float t[3] = {0, 0, 0};
};

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "Usage: fbx2fvm <input.fbx> <output.fvm> "
                             "[--instances <count>] [--threads <n>] [--ufbx-threads <n>]\n");
        return 1;
    }
    const std::string input = argv[1];
    const std::string output = argv[2];
    size_t requestedInstances = 0;
    unsigned threadCount = 0;
    int ufbxThreads = -1; // -1 = follow threadCount, 0 = disable the ufbx pool
    for (int i = 3; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--instances" && i + 1 < argc)
            requestedInstances = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::string(argv[i]) == "--threads" && i + 1 < argc)
            threadCount = static_cast<unsigned>(std::atoi(argv[i + 1]));
        else if (std::string(argv[i]) == "--ufbx-threads" && i + 1 < argc)
            ufbxThreads = std::atoi(argv[i + 1]);
    }
    if (threadCount == 0)
    {
        threadCount = std::thread::hardware_concurrency();
        if (threadCount == 0) threadCount = 4;
    }
    if (ufbxThreads < 0) ufbxThreads = static_cast<int>(threadCount);

    const auto t0 = std::chrono::high_resolution_clock::now();

    // ufbx parses large ASCII FBX files single threaded by default. Feeding it
    // a thread pool lets the ASCII array scanner run in parallel, which is the
    // dominant cost of the parse stage on 300k node scenes.
    fvm::UfbxThreadPool ufbxPool(static_cast<unsigned>(ufbxThreads));
    const bool ufbxPoolEnabled = ufbxThreads > 0;

    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.ignore_animation = true;
    opts.ignore_embedded = true;
    opts.ignore_missing_external_files = true;
    if (ufbxPoolEnabled) ufbxPool.attach(&opts.thread_opts.pool);
    ufbx_error error;
    ufbx_scene* scene = ufbx_load_file(input.c_str(), &opts, &error);
    if (!scene)
    {
        std::fprintf(stderr, "[fbx2fvm] FBX load failed: %s\n",
                     error.description.data ? error.description.data : "unknown");
        return 2;
    }
    std::printf("[fbx2fvm] scene: meshes=%zu nodes=%zu threads=%u ufbx_threads=%d\n",
                scene->meshes.count, scene->nodes.count, threadCount, ufbxThreads);
    const auto t1 = std::chrono::high_resolution_clock::now();

    tf::Executor executor(threadCount);
    tf::Taskflow taskflow;

    // --- Stage 1: extract meshes (parallel over meshes) ----------------------
    std::vector<RawMesh> raw(scene->meshes.count);
    {
        tf::Taskflow stage;
        for (size_t i = 0; i < scene->meshes.count; ++i)
        {
            stage.emplace([&, i]() { extractMesh(i, scene->meshes[i], &raw[i]); });
        }
        executor.run(stage).wait();
    }
    const auto t2 = std::chrono::high_resolution_clock::now();

    // --- Stage 2: quantize meshes (parallel over meshes) ---------------------
    std::vector<fvm::GeometryBuild> geometries(scene->meshes.count);
    std::vector<uint32_t> validRawIndices;
    {
        tf::Taskflow stage;
        for (size_t i = 0; i < scene->meshes.count; ++i)
        {
            if (raw[i].indices.empty()) continue;
            validRawIndices.push_back(static_cast<uint32_t>(i));
            stage.emplace([&, i]() { quantizeMesh(raw[i], &geometries[i]); });
        }
        executor.run(stage).wait();
    }
    const auto t3 = std::chrono::high_resolution_clock::now();

    // --- Stage 3: collect instance sources -----------------------------------
    // Map ufbx mesh pointers to the geometry indices we just wrote. Name
    // matching is unreliable for generated/duplicated FBX meshes.
    std::map<const ufbx_mesh*, uint32_t> meshToGeometry;
    std::map<std::string, uint32_t> nameToGeometry;
    for (uint32_t g = 0; g < validRawIndices.size(); ++g)
    {
        const size_t i = validRawIndices[g];
        meshToGeometry[scene->meshes[i]] = g;
        nameToGeometry[geometries[i].name] = g;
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
    if (sources.empty() && !geometries.empty())
    {
        InstanceSource src{};
        src.geometryId = 0;
        sources.push_back(src);
    }

    // --- Stage 4: build instances + properties (parallel over chunks) --------
    const size_t instanceTotal = requestedInstances > 0 ? requestedInstances : sources.size();

    // Property records are the memory bottleneck: 310k records with a hash
    // map each dominated RSS. The FVM v3 format stores them in flat tables,
    // so we build the strings directly into per-chunk buffers and merge them.
    constexpr size_t kChunkSize = 16384;
    const size_t chunkCount = (instanceTotal + kChunkSize - 1) / kChunkSize;

    struct Chunk
    {
        std::vector<fvm::Instance> instances;
        std::vector<uint32_t> propertyNameOffset;
        std::vector<uint32_t> propertyNameLength;
        std::vector<uint32_t> propertyValueCount;
        std::vector<uint32_t> propertyValueOffset;
        std::vector<uint32_t> valueTable;
        std::string strings;
        float min[3] = {1e30f, 1e30f, 1e30f};
        float max[3] = {-1e30f, -1e30f, -1e30f};
    };

    std::vector<Chunk> chunks(chunkCount);
    {
        tf::Taskflow stage;
        for (size_t c = 0; c < chunkCount; ++c)
        {
            stage.emplace([&, c]() {
                Chunk& chunk = chunks[c];
                const size_t begin = c * kChunkSize;
                const size_t end = std::min(begin + kChunkSize, instanceTotal);
                chunk.instances.resize(end - begin);
                chunk.propertyNameOffset.reserve(end - begin);
                chunk.propertyNameLength.reserve(end - begin);
                chunk.propertyValueCount.reserve(end - begin);
                chunk.propertyValueOffset.reserve(end - begin);

                auto pack = [&](const std::string& s) -> uint32_t {
                    const uint32_t offset = static_cast<uint32_t>(chunk.strings.size());
                    chunk.strings.append(s);
                    return offset;
                };

                for (size_t i = begin; i < end; ++i)
                {
                    const InstanceSource& src = sources[i % sources.size()];
                    fvm::Instance& inst = chunk.instances[i - begin];
                    inst.geometryId = src.geometryId;
                    inst.t[0] = src.t[0];
                    inst.t[1] = src.t[1];
                    inst.t[2] = src.t[2];
                    inst.propertyId = static_cast<uint32_t>(i);
                    inst.tileId = static_cast<uint32_t>(i / 4096);

                    chunk.propertyNameOffset.push_back(pack("instance_" + std::to_string(i)));
                    chunk.propertyNameLength.push_back(10 + static_cast<uint32_t>(std::to_string(i).size()));
                    chunk.propertyValueCount.push_back(2);
                    chunk.propertyValueOffset.push_back(static_cast<uint32_t>(chunk.valueTable.size() / 4));

                    const uint32_t keyOffset = pack("source_mesh");
                    const uint32_t keyLength = 11;
                    const uint32_t valueOffset = pack(geometries[src.geometryId].name);
                    const uint32_t valueLength = static_cast<uint32_t>(geometries[src.geometryId].name.size());
                    chunk.valueTable.push_back(keyOffset);
                    chunk.valueTable.push_back(keyLength);
                    chunk.valueTable.push_back(valueOffset);
                    chunk.valueTable.push_back(valueLength);

                    const uint32_t key2Offset = pack("tile");
                    const uint32_t key2Length = 4;
                    const uint32_t value2Offset = pack(std::to_string(inst.tileId));
                    const uint32_t value2Length = static_cast<uint32_t>(std::to_string(inst.tileId).size());
                    chunk.valueTable.push_back(key2Offset);
                    chunk.valueTable.push_back(key2Length);
                    chunk.valueTable.push_back(value2Offset);
                    chunk.valueTable.push_back(value2Length);

                    chunk.min[0] = std::min(chunk.min[0], src.t[0]);
                    chunk.min[1] = std::min(chunk.min[1], src.t[1]);
                    chunk.min[2] = std::min(chunk.min[2], src.t[2]);
                    chunk.max[0] = std::max(chunk.max[0], src.t[0]);
                    chunk.max[1] = std::max(chunk.max[1], src.t[1]);
                    chunk.max[2] = std::max(chunk.max[2], src.t[2]);
                }
            });
        }
        executor.run(stage).wait();
    }
    const auto t4 = std::chrono::high_resolution_clock::now();

    // --- Merge chunks into the flat model ------------------------------------
    fvm::ModelBuild model;
    model.geometries.reserve(validRawIndices.size());
    for (uint32_t g = 0; g < validRawIndices.size(); ++g)
    {
        model.geometries.push_back(std::move(geometries[validRawIndices[g]]));
    }

    model.instances.reserve(instanceTotal);
    model.properties.reserve(instanceTotal);

    fvm::PropertyBuild emptyProperty;
    for (size_t c = 0; c < chunkCount; ++c)
    {
        Chunk& chunk = chunks[c];
        for (fvm::Instance& inst : chunk.instances) model.instances.push_back(inst);
        for (size_t i = 0; i < chunk.propertyNameOffset.size(); ++i)
        {
            fvm::PropertyBuild prop;
            prop.name.assign(chunk.strings.data() + chunk.propertyNameOffset[i],
                             chunk.propertyNameLength[i]);
            const uint32_t valueCount = chunk.propertyValueCount[i];
            const uint32_t valueOffset = chunk.propertyValueOffset[i];
            for (uint32_t v = 0; v < valueCount; ++v)
            {
                const uint32_t* entry = chunk.valueTable.data() + (valueOffset + v) * 4;
                prop.values.emplace_back(
                    chunk.strings.substr(entry[0], entry[1]),
                    chunk.strings.substr(entry[2], entry[3]));
            }
            model.properties.push_back(std::move(prop));
        }
        model.header.min[0] = std::min(model.header.min[0], chunk.min[0]);
        model.header.min[1] = std::min(model.header.min[1], chunk.min[1]);
        model.header.min[2] = std::min(model.header.min[2], chunk.min[2]);
        model.header.max[0] = std::max(model.header.max[0], chunk.max[0]);
        model.header.max[1] = std::max(model.header.max[1], chunk.max[1]);
        model.header.max[2] = std::max(model.header.max[2], chunk.max[2]);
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

    const auto t5 = std::chrono::high_resolution_clock::now();
    std::printf("[fbx2fvm] geometries=%zu instances=%zu properties=%zu\n",
                model.geometries.size(), model.instances.size(), model.properties.size());
    std::printf("[fbx2fvm] parse=%.1f ms extract=%.1f ms quantize=%.1f ms "
                "instances=%.1f ms write=%.1f ms total=%.1f ms\n",
                std::chrono::duration<double, std::milli>(t1 - t0).count(),
                std::chrono::duration<double, std::milli>(t2 - t1).count(),
                std::chrono::duration<double, std::milli>(t3 - t2).count(),
                std::chrono::duration<double, std::milli>(t4 - t3).count(),
                std::chrono::duration<double, std::milli>(t5 - t4).count(),
                std::chrono::duration<double, std::milli>(t5 - t0).count());
    std::printf("[fbx2fvm] -> %s\n", output.c_str());
    return 0;
}
