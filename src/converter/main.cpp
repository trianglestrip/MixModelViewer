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
//                   [--ufbx-threads <n>] [--tile-size <n>] [--legacy-morton]
//                   [--no-colors]

#include "converter.h"
#include "fvm_format.h"
#include "mapped_file.h"
#include "profile.h"
#include "taskflow/taskflow.hpp"
// The vendored Taskflow is trimmed: taskflow.hpp does not pull in the
// algorithm headers, so FlowBuilder::sort stays declared-but-undefined and
// links as LNK2019 unless the header defining it is included explicitly.
// algorithm/sort.hpp is self-consistent (it includes taskflow.hpp itself).
#include "taskflow/algorithm/sort.hpp"
#include "ufbx.h"
#include "ufbx_thread_pool.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

namespace {



void expandInstanceAabb(const fvm::GeometryBuild& geom, const fvm::Instance& inst,
                        float outMin[3], float outMax[3])
{
    const float qx = inst.q[0], qy = inst.q[1], qz = inst.q[2], qw = inst.q[3];
    const float m[9] = {
        1 - 2 * (qy * qy + qz * qz), 2 * (qx * qy + qz * qw), 2 * (qx * qz - qy * qw),
        2 * (qx * qy - qz * qw), 1 - 2 * (qx * qx + qz * qz), 2 * (qy * qz + qx * qw),
        2 * (qx * qz + qy * qw), 2 * (qy * qz - qx * qw), 1 - 2 * (qx * qx + qy * qy)
    };
    for (int corner = 0; corner < 8; ++corner)
    {
        const float p[3] = {
            geom.min[0] + ((corner & 1) ? geom.extent[0] : 0.0f),
            geom.min[1] + ((corner & 2) ? geom.extent[1] : 0.0f),
            geom.min[2] + ((corner & 4) ? geom.extent[2] : 0.0f),
        };
        for (int row = 0; row < 3; ++row)
        {
            const float w = inst.t[row] + inst.scale *
                (m[0 * 3 + row] * p[0] + m[1 * 3 + row] * p[1] + m[2 * 3 + row] * p[2]);
            outMin[row] = std::min(outMin[row], w);
            outMax[row] = std::max(outMax[row], w);
        }
    }
}

// Pack an RGBA color into one uint32 (r in the low byte). Components are
// stored display-referred (sRGB, as authored in the FBX file); the viewer's
// vertex shader does the sRGB->linear conversion, keeping the on-disk data
// byte-comparable with authoring tools.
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
    // content and reported through the non-uniform / mirror warnings below.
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

// Extract a unit quaternion from a column-major 3x3 rotation matrix
// (columns already normalized, right-handed) and round-trip check it against
// the source matrix. glm::quat_cast does the Shepperd-method extraction that
// used to be hand-written here; glm::mat3_cast rebuilds the 3x3 for the
// error metric. Column-major indexing: m[3*c + r] = M(r, c).
bool matrixToQuaternion(const float m[9], float outQ[4], double* maxError)
{
    const glm::mat3 src = glm::make_mat3(m);
    const glm::quat q = glm::quat_cast(src);
    const float qlen = glm::length(q);
    if (qlen <= 0.0f || !std::isfinite(qlen)) return false;
    const glm::quat qn = q / qlen;

    // Round-trip: rebuild the 3x3 from the quaternion (column-major, the
    // same layout the GLSL quatToMat3 shader helper uses) and compare.
    const glm::mat3 back = glm::mat3_cast(qn);
    const float* m2 = glm::value_ptr(back);
    double err = 0.0;
    for (int i = 0; i < 9; ++i) err = std::max(err, static_cast<double>(std::fabs(m[i] - m2[i])));
    if (maxError) *maxError = err;

    outQ[0] = qn.x;
    outQ[1] = qn.y;
    outQ[2] = qn.z;
    outQ[3] = qn.w;
    return true;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "Usage: fbx2fvm <input.fbx> <output.fvm> "
                             "[--instances <count>] [--threads <n>] [--ufbx-threads <n>] "
                             "[--tile-size <n|auto>] [--legacy-morton] [--no-colors] [--no-dedup] [--no-index-dedup] [--split-tris <n>]\n");
        return 1;
    }
    const std::string input = argv[1];
    const std::string output = argv[2];
    size_t requestedInstances = 0;
    unsigned threadCount = 0;
    int ufbxThreads = -1; // -1 = follow threadCount, 0 = disable the ufbx pool
    size_t tileSize = 1024; // 0 = legacy index-order tiles, no tile table
    bool autoTileSize = false; // --tile-size auto: derive from instance count
    bool legacyMorton = false; // old normalized-21-bit codes (A/B benchmark)
    bool extractColors = true; // per-instance colors from the first material
    bool dedupGeometries = true; // merge byte-identical quantized meshes
    bool dedupVerts = true;      // merge identical quantized corners (--no-index-dedup to disable)
    size_t splitTris = 0;        // split meshes larger than N triangles (0 = off)
    for (int i = 3; i < argc; ++i)
    {
        if (std::string(argv[i]) == "--instances" && i + 1 < argc)
            requestedInstances = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::string(argv[i]) == "--threads" && i + 1 < argc)
            threadCount = static_cast<unsigned>(std::atoi(argv[i + 1]));
        else if (std::string(argv[i]) == "--ufbx-threads" && i + 1 < argc)
            ufbxThreads = std::atoi(argv[i + 1]);
        else if (std::string(argv[i]) == "--tile-size" && i + 1 < argc)
        {
            const std::string value = argv[++i];
            if (value == "auto")
                autoTileSize = true;
            else
                tileSize = std::strtoull(value.c_str(), nullptr, 10);
        }
        else if (std::string(argv[i]) == "--legacy-morton")
            legacyMorton = true;
        else if (std::string(argv[i]) == "--no-colors")
            extractColors = false;
        else if (std::string(argv[i]) == "--no-dedup")
            dedupGeometries = false;
        else if (std::string(argv[i]) == "--index-dedup")
            dedupVerts = true;
        else if (std::string(argv[i]) == "--no-index-dedup")
            dedupVerts = false;
        else if (std::string(argv[i]) == "--split-tris" && i + 1 < argc)
            splitTris = std::strtoull(argv[i + 1], nullptr, 10);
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
    ufbx_scene* scene = nullptr;
    {
        // Fine-grained zone: the old summary line lumped parse into t0..t1
        // only; the profile table splits it from the node collection below.
        FVM_SCOPED_TIMER("parse");
        // Feed ufbx from a read-only file mapping instead of ufbx_load_file's
        // full-heap read: the ASCII arrays are scanned straight from the
        // mapped pages, so a multi-hundred-MB intermediate FBX never gets
        // copied into the heap first.
        fvm::MappedFile mapped;
        std::string mmapError;
        if (mapped.open(input, &mmapError))
        {
            scene = ufbx_load_memory(mapped.data(), mapped.size(), &opts, &error);
            if (!scene)
            {
                std::fprintf(stderr, "[fbx2fvm] FBX load failed: %s\n",
                             error.description.data ? error.description.data : "unknown");
                return 2;
            }
        }
        else
        {
            std::fprintf(stderr, "[fbx2fvm] mmap failed (%s), falling back to stdio\n",
                         mmapError.c_str());
            scene = ufbx_load_file(input.c_str(), &opts, &error);
            if (!scene)
            {
                std::fprintf(stderr, "[fbx2fvm] FBX load failed: %s\n",
                             error.description.data ? error.description.data : "unknown");
                return 2;
            }
        }
    }
    std::printf("[fbx2fvm] scene: meshes=%zu nodes=%zu threads=%u ufbx_threads=%d\n",
                scene->meshes.count, scene->nodes.count, threadCount, ufbxThreads);
    {
        // Embedded texture payloads (raw PNG/JPEG bytes) ufbx exposes. They are
        // not converted yet: no image decoder is vendored in this project.
        size_t embeddedBytes = 0;
        for (size_t i = 0; i < scene->texture_files.count; ++i)
            embeddedBytes += scene->texture_files[i].content.size;
        std::printf("[fbx2fvm] textures: files=%zu embedded=%.1f KB\n",
                    scene->texture_files.count, embeddedBytes / 1024.0);
    }
    const auto t1 = std::chrono::high_resolution_clock::now();

    tf::Executor executor(threadCount);
    tf::Taskflow taskflow;

    // --- Stage 1: extract meshes (parallel over meshes) ----------------------
    std::vector<RawMesh> raw(scene->meshes.count);
    {
        FVM_SCOPED_TIMER("extract");
        tf::Taskflow stage;
        for (size_t i = 0; i < scene->meshes.count; ++i)
        {
            stage.emplace([&, i]() { extractMesh(i, scene->meshes[i], &raw[i]); });
        }
        executor.run(stage).wait();
    }
    // Sum the conditioning counters and report once; the viewer derives the
    // backface-culling header flag from this pass having run (always on).
    size_t degenerateTotal = 0;
    size_t flippedTotal = 0;
    for (const RawMesh& mesh : raw)
    {
        degenerateTotal += mesh.degenerate;
        flippedTotal += mesh.flipped;
    }
    std::printf("[fbx2fvm] conditioning: degenerate=%zu flipped=%zu\n",
                degenerateTotal, flippedTotal);
    const auto t2 = std::chrono::high_resolution_clock::now();

    // --- Stage 2: expand split pieces + quantize (parallel over pieces) ------
    // Material split (per-face material): always on when a mesh has multiple
    // face materials, so each geometry maps to one material. Spatial split is
    // optional (--split-tris) and runs after material split.
    struct Piece { RawMesh mesh; size_t sourceMesh = 0; };
    std::vector<Piece> pieces;
    pieces.reserve(scene->meshes.count);
    size_t materialSplitCount = 0;
    for (size_t i = 0; i < scene->meshes.count; ++i)
    {
        if (raw[i].indices.empty()) continue;
        std::vector<RawMesh> byMat = splitByMaterial(std::move(raw[i]));
        if (byMat.size() > 1) materialSplitCount += byMat.size() - 1;
        for (auto& m : byMat)
        {
            std::vector<RawMesh> split = splitRawMesh(std::move(m), splitTris);
            for (auto& s : split) pieces.push_back({std::move(s), i});
        }
    }
    if (materialSplitCount > 0)
        std::printf("[fbx2fvm] material split: +%zu pieces from per-face materials\n", materialSplitCount);
    if (splitTris > 0)
        std::printf("[fbx2fvm] spatial split: %zu source meshes -> %zu pieces (splitTris=%zu)\n",
                    scene->meshes.count, pieces.size(), splitTris);

    std::vector<fvm::GeometryBuild> geometries(pieces.size());
    {
        FVM_SCOPED_TIMER("quantize");
        tf::Taskflow stage;
        for (size_t p = 0; p < pieces.size(); ++p)
            stage.emplace([&, p]() {
                quantizeMesh(pieces[p].mesh, &geometries[p], dedupVerts);
                geometries[p].materialIndex = pieces[p].mesh.materialIndex;
            });
        executor.run(stage).wait();
    }
    const auto t3 = std::chrono::high_resolution_clock::now();

    // --- Stage 2.5: geometry dedup (Navisworks "merge duplicates") -----------
    // Hashing the quantized content merges byte-identical pieces into a single
    // geometry. One source mesh may map to multiple compact geometries (split).
    std::map<const ufbx_mesh*, std::vector<uint32_t>> meshToGeometry;
    std::map<std::string, std::vector<uint32_t>> nameToGeometry;
    {
        FVM_SCOPED_TIMER("geometry_dedup");
        const size_t meshTotal = pieces.size();
        std::vector<uint32_t> canonical(meshTotal); // piece -> final compact id
        std::vector<uint32_t> validPieceIndices;     // compact id -> piece index
        if (dedupGeometries)
        {
            std::unordered_map<uint64_t, std::vector<uint32_t>> buckets;
            const auto mix = [](uint64_t h, const void* data, size_t bytes) {
                const uint8_t* p = static_cast<const uint8_t*>(data);
                for (size_t b = 0; b < bytes; ++b) { h ^= p[b]; h *= 1099511628211ull; }
                return h;
            };
            const auto contentHash = [&mix](const fvm::GeometryBuild& gb) {
                uint64_t h = 1469598103934665603ull;
                h = mix(h, gb.min, sizeof(gb.min));
                h = mix(h, gb.extent, sizeof(gb.extent));
                h = mix(h, gb.positions.data(), gb.positions.size() * sizeof(int16_t));
                h = mix(h, gb.normals.data(), gb.normals.size() * sizeof(int8_t));
                h = mix(h, gb.indices.data(), gb.indices.size() * sizeof(uint32_t));
                h = mix(h, gb.triColors.data(), gb.triColors.size() * sizeof(uint32_t));
                // UV seams: same position/normal can carry different UVs.
                h = mix(h, gb.uvs.data(), gb.uvs.size() * sizeof(float));
                return h;
            };
            const auto contentEqual = [](const fvm::GeometryBuild& a, const fvm::GeometryBuild& b) {
                return std::memcmp(a.min, b.min, sizeof(a.min)) == 0 &&
                       std::memcmp(a.extent, b.extent, sizeof(a.extent)) == 0 &&
                       a.positions == b.positions && a.normals == b.normals &&
                       a.indices == b.indices && a.triColors == b.triColors &&
                       a.uvs == b.uvs;
            };
            size_t savedVertices = 0;
            for (uint32_t g = 0; g < meshTotal; ++g)
            {
                const fvm::GeometryBuild& gb = geometries[g];
                canonical[g] = g;
                const uint64_t h = contentHash(gb);
                auto it = buckets.find(h);
                if (it != buckets.end())
                {
                    for (uint32_t cand : it->second)
                    {
                        if (contentEqual(gb, geometries[cand]))
                        {
                            canonical[g] = cand;
                            savedVertices += gb.positions.size() / 3;
                            break;
                        }
                    }
                }
                if (canonical[g] == g) buckets[h].push_back(g);
            }
            std::unordered_map<uint32_t, uint32_t> newId;
            newId.reserve(meshTotal);
            validPieceIndices.reserve(meshTotal);
            for (uint32_t g = 0; g < meshTotal; ++g)
            {
                const uint32_t canon = canonical[g];
                auto fit = newId.find(canon);
                if (fit == newId.end())
                {
                    fit = newId.emplace(canon, static_cast<uint32_t>(validPieceIndices.size())).first;
                    validPieceIndices.push_back(canon);
                }
                canonical[g] = fit->second;
            }
            if (meshTotal != validPieceIndices.size())
            {
                std::printf("[fbx2fvm] geometry dedup: %zu pieces -> %zu unique "
                            "(%zu vertex copies dropped)\n",
                            meshTotal, validPieceIndices.size(), savedVertices);
            }
            // Map source mesh -> list of compact geometry ids (one per piece).
            for (uint32_t g = 0; g < meshTotal; ++g)
            {
                const size_t srcMesh = pieces[g].sourceMesh;
                auto& ids = meshToGeometry[scene->meshes[srcMesh]];
                const uint32_t id = canonical[g];
                if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
                auto& byName = nameToGeometry[geometries[g].name];
                if (std::find(byName.begin(), byName.end(), id) == byName.end()) byName.push_back(id);
            }
        }
        else
        {
            // Dedup disabled: identity remap.
            validPieceIndices.resize(meshTotal);
            for (uint32_t g = 0; g < meshTotal; ++g)
            {
                canonical[g] = g;
                validPieceIndices[g] = g;
                const size_t srcMesh = pieces[g].sourceMesh;
                meshToGeometry[scene->meshes[srcMesh]].push_back(g);
                nameToGeometry[geometries[g].name].push_back(g);
            }
        }
        // Compact geometries into final order.
        std::vector<fvm::GeometryBuild> compact;
        compact.reserve(validPieceIndices.size());
        for (uint32_t idx : validPieceIndices) compact.push_back(std::move(geometries[idx]));
        geometries = std::move(compact);
    }

    // --- Stage 3: collect instance sources -----------------------------------
    // Chunked parallel node traversal: every task owns a disjoint node-index
    // range and writes into its OWN local vector + counters, so there is no
    // shared mutable state and no locking. Appending the chunk vectors in
    // chunk (== node index) order after the join reproduces the exact element
    // order of the previous serial loop, keeping the output deterministic.
    constexpr size_t kCollectChunkSize = 16384;
    const size_t nodeCount = scene->nodes.count;
    const size_t collectChunkCount =
        (nodeCount + kCollectChunkSize - 1) / kCollectChunkSize;

    struct CollectChunk
    {
        std::vector<InstanceSource> sources;
        size_t nodesWithMesh = 0;
        size_t rotatedNodes = 0;
        size_t mirroredNodes = 0;
        double maxQuatError = 0.0;
    };

    std::vector<CollectChunk> collectChunks(collectChunkCount);
    {
        FVM_SCOPED_TIMER("instance_collect");
        tf::Taskflow stage;
        for (size_t c = 0; c < collectChunkCount; ++c)
        {
            stage.emplace([&, c]() {
                CollectChunk& out = collectChunks[c];
                const size_t begin = c * kCollectChunkSize;
                const size_t end = std::min(begin + kCollectChunkSize, nodeCount);
                for (size_t n = begin; n < end; ++n)
                {
                    const ufbx_node* node = scene->nodes[n];
                    if (!node->mesh) continue;
                    ++out.nodesWithMesh;
                    const std::vector<uint32_t>* gids = nullptr;
                    const auto meshIt = meshToGeometry.find(node->mesh);
                    if (meshIt != meshToGeometry.end())
                    {
                        gids = &meshIt->second;
                    }
                    else
                    {
                        const std::string nodeMeshName(node->mesh->name.data, node->mesh->name.length);
                        const auto nameIt = nameToGeometry.find(nodeMeshName);
                        if (nameIt == nameToGeometry.end()) continue;
                        gids = &nameIt->second;
                    }
                    // Build one instance per geometry piece (split meshes expand).
                    const std::vector<uint32_t>& gidList = *gids;
                    for (size_t gi = 0; gi < gidList.size(); ++gi)
                    {
                    InstanceSource src{};
                    src.geometryId = gidList[gi];
                    if (extractColors && node->materials.count > 0)
                    {
                        const int32_t mi = geometries[src.geometryId].materialIndex;
                        const size_t matIdx = (mi >= 0 && static_cast<size_t>(mi) < node->materials.count)
                            ? static_cast<size_t>(mi) : 0;
                        src.color = materialColor(node->materials.data[matIdx]);
                    }
                    src.name = std::string(node->name.data, node->name.length);
                    if (src.name.empty()) src.name = "node_" + std::to_string(n);
                    {
                        // Walk the source parents once: the chain feeds both
                        // the display path and the explicit scene-graph ids.
                        std::vector<std::string> chain;
                        chain.push_back(src.name);
                        const ufbx_node* p = node->parent;
                        int depth = 0;
                        while (p && p->name.length > 0 && depth < 32)
                        {
                            chain.push_back(std::string(p->name.data, p->name.length));
                            p = p->parent;
                            ++depth;
                        }
                        std::reverse(chain.begin(), chain.end());
                        std::string path;
                        for (const std::string& seg : chain)
                        {
                            if (!path.empty()) path.push_back('/');
                            path += seg;
                        }
                        src.nodePath = path;
                        src.nodeChain = std::move(chain);
                    }
                    src.t[0] = static_cast<float>(node->geometry_to_world.cols[3].x);
                    src.t[1] = static_cast<float>(node->geometry_to_world.cols[3].y);
                    src.t[2] = static_cast<float>(node->geometry_to_world.cols[3].z);

                    // Extract rotation + uniform scale from the 3x3 part. Columns are
                    // the transformed basis vectors; their lengths are the scale along
                    // each original axis.
                    const double cx = std::sqrt(
                        static_cast<double>(node->geometry_to_world.cols[0].x) * node->geometry_to_world.cols[0].x +
                        static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[0].y +
                        static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[0].z);
                    const double cy = std::sqrt(
                        static_cast<double>(node->geometry_to_world.cols[1].x) * node->geometry_to_world.cols[1].x +
                        static_cast<double>(node->geometry_to_world.cols[1].y) * node->geometry_to_world.cols[1].y +
                        static_cast<double>(node->geometry_to_world.cols[1].z) * node->geometry_to_world.cols[1].z);
                    const double cz = std::sqrt(
                        static_cast<double>(node->geometry_to_world.cols[2].x) * node->geometry_to_world.cols[2].x +
                        static_cast<double>(node->geometry_to_world.cols[2].y) * node->geometry_to_world.cols[2].y +
                        static_cast<double>(node->geometry_to_world.cols[2].z) * node->geometry_to_world.cols[2].z);
                    const double avgScale = (cx + cy + cz) / 3.0;
                    const double skew = avgScale > 0.0
                        ? std::max(std::max(std::fabs(cx - avgScale), std::fabs(cy - avgScale)),
                                   std::fabs(cz - avgScale)) / avgScale
                        : 0.0;
                    if (skew > 0.1)
                    {
                        std::fprintf(stderr, "[fbx2fvm] warning: node %zu has non-uniform scale "
                                             "(%.3f, %.3f, %.3f); rendering as uniform %.4f\n",
                                     n, cx, cy, cz, avgScale);
                    }
                    const double det =
                        static_cast<double>(node->geometry_to_world.cols[0].x) *
                            (static_cast<double>(node->geometry_to_world.cols[1].y) * node->geometry_to_world.cols[2].z -
                             static_cast<double>(node->geometry_to_world.cols[1].z) * node->geometry_to_world.cols[2].y) -
                        static_cast<double>(node->geometry_to_world.cols[1].x) *
                            (static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[2].z -
                             static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[2].y) +
                        static_cast<double>(node->geometry_to_world.cols[2].x) *
                            (static_cast<double>(node->geometry_to_world.cols[0].y) * node->geometry_to_world.cols[1].z -
                             static_cast<double>(node->geometry_to_world.cols[0].z) * node->geometry_to_world.cols[1].y);
                    src.scale = static_cast<float>(avgScale);
                    if (det < 0.0)
                    {
                        ++out.mirroredNodes;
                        // Fold the mirror into a negative scale (see InstanceSource note).
                        src.scale = -src.scale;
                    }

                    // Normalize the columns into a pure rotation matrix, then extract
                    // the quaternion with a round-trip error check.
                    float r[9];
                    if (avgScale > 1e-9)
                    {
                        for (int col = 0; col < 3; ++col)
                        {
                            const ufbx_vec3& colVec = node->geometry_to_world.cols[col];
                            const float inv = static_cast<float>(1.0 / (col == 0 ? cx : (col == 1 ? cy : cz)));
                            r[col * 3 + 0] = static_cast<float>(colVec.x) * inv;
                            r[col * 3 + 1] = static_cast<float>(colVec.y) * inv;
                            r[col * 3 + 2] = static_cast<float>(colVec.z) * inv;
                        }
                        if (det < 0.0)
                        {
                            // Undo the mirror folded into scale: flip one column so the
                            // basis is right-handed again.
                            r[6] = -r[6]; r[7] = -r[7]; r[8] = -r[8];
                        }
                        double err = 0.0;
                        if (matrixToQuaternion(r, src.q, &err))
                            out.maxQuatError = std::max(out.maxQuatError, err);
                    }
                    if (std::fabs(src.q[3] - 1.0f) > 1e-4f) ++out.rotatedNodes;

                    out.sources.push_back(src);
                    }
                }
            });
        }
        executor.run(stage).wait();
    }

    // Ordered merge: chunks in index order reproduce the serial traversal's
    // source order exactly; counters sum, quat error takes the max.
    std::vector<InstanceSource> sources;
    size_t nodesWithMesh = 0;
    size_t rotatedNodes = 0;
    size_t mirroredNodes = 0;
    double maxQuatError = 0.0;
    for (CollectChunk& chunk : collectChunks)
    {
        sources.insert(sources.end(), chunk.sources.begin(), chunk.sources.end());
        nodesWithMesh += chunk.nodesWithMesh;
        rotatedNodes += chunk.rotatedNodes;
        mirroredNodes += chunk.mirroredNodes;
        maxQuatError = std::max(maxQuatError, chunk.maxQuatError);
    }
    std::printf("[fbx2fvm] nodes with mesh=%zu mapped sources=%zu rotated=%zu mirrored=%zu "
                "maxQuatError=%.2e\n",
                nodesWithMesh, sources.size(), rotatedNodes, mirroredNodes, maxQuatError);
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
        // Per-instance RGBA8, same order as chunk.instances; the parallel
        // merge copies it into model.colors at the same disjoint range.
        std::vector<uint32_t> colors;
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
        FVM_SCOPED_TIMER("instance_build");
        tf::Taskflow stage;
        for (size_t c = 0; c < chunkCount; ++c)
        {
            stage.emplace([&, c]() {
                Chunk& chunk = chunks[c];
                const size_t begin = c * kChunkSize;
                const size_t end = std::min(begin + kChunkSize, instanceTotal);
                chunk.instances.resize(end - begin);
                chunk.colors.reserve(end - begin);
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
                    // geometryId is already a compact id into `geometries`.
                    const fvm::GeometryBuild& srcGeom = geometries[src.geometryId];
                    inst.t[0] = src.t[0];
                    inst.t[1] = src.t[1];
                    inst.t[2] = src.t[2];
                    inst.q[0] = src.q[0];
                    inst.q[1] = src.q[1];
                    inst.q[2] = src.q[2];
                    inst.q[3] = src.q[3];
                    inst.scale = src.scale;
                    inst.propertyId = static_cast<uint32_t>(i);
                    inst.tileId = static_cast<uint32_t>(i / 4096);
                    chunk.colors.push_back(src.color);

                    const std::string propName = src.name.empty() ? ("instance_" + std::to_string(i)) : src.name;
                    chunk.propertyNameOffset.push_back(pack(propName));
                    chunk.propertyNameLength.push_back(static_cast<uint32_t>(propName.size()));
                    chunk.propertyValueCount.push_back(5);
                    chunk.propertyValueOffset.push_back(static_cast<uint32_t>(chunk.valueTable.size() / 4));

                    const uint32_t keyOffset = pack("source_mesh");
                    const uint32_t keyLength = 11;
                    const uint32_t valueOffset = pack(srcGeom.name);
                    const uint32_t valueLength = static_cast<uint32_t>(srcGeom.name.size());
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

                    // Third pair: the packed color as readable text, so the
                    // HUD/property dump shows what the shader consumes.
                    char colorText[32];
                    std::snprintf(colorText, sizeof(colorText), "%u,%u,%u,%u",
                                  src.color & 0xffu, (src.color >> 8) & 0xffu,
                                  (src.color >> 16) & 0xffu, (src.color >> 24) & 0xffu);
                    const uint32_t key3Offset = pack("color");
                    const uint32_t key3Length = 5;
                    const uint32_t value3Offset = pack(colorText);
                    const uint32_t value3Length = static_cast<uint32_t>(std::strlen(colorText));
                    chunk.valueTable.push_back(key3Offset);
                    chunk.valueTable.push_back(key3Length);
                    chunk.valueTable.push_back(value3Offset);
                    chunk.valueTable.push_back(value3Length);

                    // Fourth pair: full node path for hierarchy/subtree selection.
                    const std::string& nodePath = src.nodePath.empty() ? propName : src.nodePath;
                    const uint32_t key4Offset = pack("node_path");
                    const uint32_t key4Length = 9;
                    const uint32_t value4Offset = pack(nodePath);
                    const uint32_t value4Length = static_cast<uint32_t>(nodePath.size());
                    chunk.valueTable.push_back(key4Offset);
                    chunk.valueTable.push_back(key4Length);
                    chunk.valueTable.push_back(value4Offset);
                    chunk.valueTable.push_back(value4Length);

                    // Fifth pair: the explicit hierarchy chain, unit-separator
                    // joined so names containing '/' stay unambiguous. The
                    // scene-graph section is built from this.
                    std::string chainText;
                    for (const std::string& seg : src.nodeChain)
                    {
                        if (!chainText.empty()) chainText.push_back('\x1f');
                        chainText += seg;
                    }
                    if (chainText.empty()) chainText = nodePath;
                    const uint32_t key5Offset = pack("node_chain");
                    const uint32_t key5Length = 10;
                    const uint32_t value5Offset = pack(chainText);
                    const uint32_t value5Length = static_cast<uint32_t>(chainText.size());
                    chunk.valueTable.push_back(key5Offset);
                    chunk.valueTable.push_back(key5Length);
                    chunk.valueTable.push_back(value5Offset);
                    chunk.valueTable.push_back(value5Length);

                    expandInstanceAabb(srcGeom, inst, chunk.min, chunk.max);
                }
            });
        }
        executor.run(stage).wait();
    }
    const auto t4 = std::chrono::high_resolution_clock::now();

    // --- Merge chunks into the flat model ------------------------------------
    fvm::ModelBuild model;
    // geometries is already compacted by dedup stage.
    model.geometries = std::move(geometries);

    // Feature edges for "shaded with edges" (P0): per-geometry ranges index
    // one global pool of local vertex-index pairs. finalizeMesh already
    // computed boundary/crease edges per RawMesh, so split pieces carry their
    // own (correct) edge set instead of re-deriving it from unindexed corners.
    {
        FVM_SCOPED_TIMER("edges");
        model.edgeRanges.resize(model.geometries.size());
        size_t totalEdgeIdx = 0;
        for (size_t gi = 0; gi < model.geometries.size(); ++gi)
        {
            model.edgeRanges[gi].first = static_cast<uint32_t>(totalEdgeIdx);
            model.edgeRanges[gi].count = static_cast<uint32_t>(model.geometries[gi].edges.size());
            totalEdgeIdx += model.geometries[gi].edges.size();
        }
        model.edgeIndices.clear();
        model.edgeIndices.reserve(totalEdgeIdx);
        for (const auto& g : model.geometries)
            model.edgeIndices.insert(model.edgeIndices.end(), g.edges.begin(), g.edges.end());
        std::printf("[fbx2fvm] edges: %zu indices (%zu edges) across %zu geometries\n",
                    model.edgeIndices.size(), model.edgeIndices.size() / 2, model.geometries.size());
    }

    // Per-face material colors (P1): one RGBA8 per triangle, packed by geometry.
    {
        bool any = false;
        for (const auto& g : model.geometries) { if (!g.triColors.empty()) { any = true; break; } }
        if (any)
        {
            model.triColorRanges.resize(model.geometries.size());
            size_t total = 0;
            for (size_t gi = 0; gi < model.geometries.size(); ++gi)
            {
                const auto& g = model.geometries[gi];
                model.triColorRanges[gi].first = static_cast<uint32_t>(total);
                model.triColorRanges[gi].count = static_cast<uint32_t>(g.triColors.size());
                total += g.triColors.size();
            }
            model.triColors.clear();
            model.triColors.reserve(total);
            for (const auto& g : model.geometries)
                model.triColors.insert(model.triColors.end(), g.triColors.begin(), g.triColors.end());
            std::printf("[fbx2fvm] tri-colors: %zu triangles across %zu geometries\n",
                        model.triColors.size(), model.geometries.size());
        }
    }

    // Material table (texture pipeline, first step): one record per distinct
    // face color already carried by the triangles (the converter's stand-in
    // for a source material), referenced from GeometryBuild.materialId.
    // Entry 0 is the default material. No texture data yet - textureId 0.
    {
        std::map<uint32_t, uint32_t> colorToMaterial;
        colorToMaterial[0xffffffffu] = 0; // default (white)
        model.materials.push_back(fvm::MaterialRecord{});
        for (auto& g : model.geometries)
        {
            const uint32_t c = g.triColors.empty() ? 0xffffffffu : g.triColors[0];
            auto it = colorToMaterial.find(c);
            if (it == colorToMaterial.end())
            {
                fvm::MaterialRecord m;
                m.baseColor[0] = static_cast<float>((c >> 0) & 0xffu) / 255.0f;
                m.baseColor[1] = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                m.baseColor[2] = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                m.baseColor[3] = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                it = colorToMaterial.emplace(c, static_cast<uint32_t>(model.materials.size())).first;
                model.materials.push_back(m);
            }
            g.materialId = it->second;
        }
        std::printf("[fbx2fvm] materials: %zu (from face colors)\n", model.materials.size());
    }

    // Chunk c owns the disjoint range [c*kChunkSize, min(end, instanceTotal)),
    // so parallel fills cannot race. Pre-sizing both arrays replaces the
    // ordered push_back walk; element order is preserved because each chunk
    // writes exactly the elements its data was built for.
    model.instances.resize(instanceTotal);
    model.colors.resize(instanceTotal);
    model.properties.resize(instanceTotal);
    {
        FVM_SCOPED_TIMER("merge");
        tf::Taskflow stage;
        for (size_t c = 0; c < chunkCount; ++c)
        {
            stage.emplace([&, c]() {
                const Chunk& chunk = chunks[c];
                const size_t begin = c * kChunkSize;
                const size_t end = std::min(begin + kChunkSize, instanceTotal);
                for (size_t i = 0; i < chunk.instances.size(); ++i)
                {
                    model.instances[begin + i] = chunk.instances[i];
                    model.colors[begin + i] = chunk.colors[i];
                }
                // Same per-property construction as the serial version: build
                // the strings from this chunk's own tables, then move the
                // record into its slot of the flat array.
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
                    model.properties[begin + i] = std::move(prop);
                }
            });
        }
        executor.run(stage).wait();
    }

    // Header min/max folds the per-chunk bounds; serial because it is O(chunks).
    // Seed from infinities, not the Header's zero defaults: folding into 0
    // pinned the bounds at the origin for single-quadrant scenes (the whole
    // model in positive coordinates got a min of 0), skewing box-fit framing.
    if (chunkCount > 0)
    {
        for (int c = 0; c < 3; ++c)
        {
            model.header.min[c] = 1e30f;
            model.header.max[c] = -1e30f;
        }
    }
    for (size_t c = 0; c < chunkCount; ++c)
    {
        const Chunk& chunk = chunks[c];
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
    // Header flags drive the viewer's render state (see HeaderFlags in
    // fvm_format.h). The conditioning pass always runs, so winding is always
    // unified; a mirrored scene must keep culling off because negative-scale
    // instances flip the screen-space winding of the shared geometry.
    model.header.flags = fvm::kFlagWindingUnified;
    if (mirroredNodes > 0) model.header.flags |= fvm::kFlagHasMirrored;
    if (!model.colors.empty()) model.header.flags |= fvm::kFlagHasColors;

    // --- Stage 5: spatial Morton tiling --------------------------------------
    //
    // Index-order tiles (i / tileSize) are useless for culling: neighbouring
    // instance ids can sit on opposite ends of the scene. Sort the instances
    // by the Morton code of their normalized position, chunk the sorted order
    // into fixed-size tiles, and record a conservative world AABB per tile.
    // The AABB is grown by the world-space half-diagonal of every member
    // (rotation-invariant, so the quaternion does not matter), which makes a
    // failed frustum plane test a guarantee that the tile is empty.
    //
    // --tile-size 0 keeps the pre-tile behaviour (index buckets, no tile
    // table) so the two culling strategies can be A/B benchmarked from the
    // same binary: the viewer falls back to thread-per-instance culling when
    // the file has no tile section.
    if (autoTileSize)
    {
        // Target ~8192 tiles: fine enough that a tile AABB can separate
        // depth layers (what software / Hi-Z occlusion needs), coarse enough
        // to keep the per-frame activation upload flat. Power-of-two sizes
        // keep every cull workgroup busy.
        const size_t target = std::max<size_t>(1, model.instances.size() / 8192);
        size_t candidate = 16;
        while (candidate < 4096 && candidate * 2 <= target)
            candidate *= 2;
        tileSize = candidate;
        std::printf("[fbx2fvm] auto tile-size: %zu (%zu instances, target ~8192 tiles)\n",
                    tileSize, model.instances.size());
    }

    if (tileSize > 0)
    {
        FVM_SCOPED_TIMER("tile");
        const size_t n = model.instances.size();
        const size_t kTileSize = tileSize;
        // The viewer's activation uniform holds up to 1024 tile entries; keep
        // the tile table within that budget.
        const size_t tileCount = n ? (n + kTileSize - 1) / kTileSize : 0;

        // Per-geometry local AABB center, used to place instances spatially.
        // The instance transform composes as world = R * (local * scale) + t,
        // so the translation point is NOT the geometry position: IFC-derived
        // meshes legitimately keep their own local frame far from the object
        // origin (measured: up to 55 m offset on S1_Electrical). Bucketing by
        // t alone produced tile AABBs that did not contain their geometry,
        // which made near views drop whole tiles (the "approach and geometry
        // vanishes" report). Every spatial decision below therefore uses the
        // transformed local AABB.
        const size_t geomCount = model.geometries.size();

        auto morton3 = [](uint32_t x, uint32_t y, uint32_t z) -> uint64_t {
            // Interleave the low 21 bits of each axis: 21 bits give a 2M
            // resolution per axis, far beyond any single-scene need. The
            // bit-by-bit loop is slow in theory but 310k instances cost a few
            // milliseconds, and it cannot suffer magic-constant bugs.
            uint64_t code = 0;
            for (int b = 0; b < 21; ++b)
            {
                const uint64_t bit = uint64_t(1) << b;
                code |= ((uint64_t(x) & bit) << (2 * b + 0))
                      | ((uint64_t(y) & bit) << (2 * b + 1))
                      | ((uint64_t(z) & bit) << (2 * b + 2));
            }
            return code;
        };

        float sceneMin[3], sceneExtent[3];
        for (int c = 0; c < 3; ++c)
        {
            sceneMin[c] = model.header.min[c];
            sceneExtent[c] = model.header.max[c] - model.header.min[c];
        }

        // Round 7: physical cell grid (default). The old scheme normalized
        // every axis to 21 bits, making the Z-order code blind to the scene's
        // aspect ratio; tile AABBs interleaved along the view depth, which is
        // the measured root cause of the CPU occluder's zero gain
        // (BENCHMARK.md 11). Cells are now near-cubic in world space: the
        // cell size comes from the scene volume over the target tile count
        // and each axis resolution is proportional to its physical extent.
        // --legacy-morton restores the normalized codes for A/B benchmarking.
        const double targetCells =
            std::max<double>(1.0, static_cast<double>(n) / static_cast<double>(kTileSize));
        const double volume =
            static_cast<double>(sceneExtent[0]) * sceneExtent[1] * sceneExtent[2];
        const double cellSize = volume > 0.0
            ? std::cbrt(volume / targetCells)
            : std::max(std::max(std::max(static_cast<double>(sceneExtent[0]),
                                         static_cast<double>(sceneExtent[1])),
                                static_cast<double>(sceneExtent[2])),
                       1e-3);
        uint32_t gridRes[3];
        uint32_t maxBits = 0;
        for (int a = 0; a < 3; ++a)
        {
            const double res = sceneExtent[a] > 0.0
                ? std::ceil(static_cast<double>(sceneExtent[a]) / cellSize) : 1.0;
            gridRes[a] = static_cast<uint32_t>(std::min(2048.0, std::max(1.0, res)));
            uint32_t bits = 0;
            while (bits < 31 && (1u << bits) < gridRes[a]) ++bits;
            maxBits = std::max(maxBits, bits);
        }
        std::printf("[fbx2fvm] grid: res=%ux%ux%u cell=%.4f%s\n",
                    gridRes[0], gridRes[1], gridRes[2], cellSize,
                    legacyMorton ? " (legacy-morton overrides)" : "");

        // Per-axis-bit Morton: the grid dims are physically proportioned, so
        // neighboring cells in world space stay close in code order. With
        // res <= 2048 the code fits in 3 * 11 = 33 bits.
        auto mortonGrid = [maxBits](const uint32_t cell[3]) -> uint64_t {
            uint64_t code = 0;
            for (uint32_t b = 0; b < maxBits; ++b)
            {
                const uint64_t bit = uint64_t(1) << b;
                code |= (((uint64_t(cell[0]) & bit) >> b) << (3 * b + 0))
                      | (((uint64_t(cell[1]) & bit) >> b) << (3 * b + 1))
                      | (((uint64_t(cell[2]) & bit) >> b) << (3 * b + 2));
            }
            return code;
        };

        std::vector<uint64_t> codes(n);
        std::vector<uint32_t> order(n);
        // Embarrassingly parallel fill: iteration i only reads
        // model.instances[i] and writes codes[i]/order[i]. Chunked exactly
        // like the other stages so 310k instances do not spawn per-element
        // tasks.
        {
            constexpr size_t kFillChunkSize = 16384;
            const size_t fillChunkCount = (n + kFillChunkSize - 1) / kFillChunkSize;
            tf::Taskflow fill;
            for (size_t c = 0; c < fillChunkCount; ++c)
            {
                fill.emplace([&, c]() {
                    const size_t begin = c * kFillChunkSize;
                    const size_t end = std::min(begin + kFillChunkSize, n);
                    for (size_t i = begin; i < end; ++i)
                    {
                        const fvm::Instance& inst = model.instances[i];
                        // Spatial position = transformed local AABB center,
                        // not the translation point (see the geomCount note
                        // above). Instances of the same node share t but can
                        // sit anywhere inside the model.
                        float ibMin[3] = {1e30f, 1e30f, 1e30f};
                        float ibMax[3] = {-1e30f, -1e30f, -1e30f};
                        if (inst.geometryId < geomCount)
                            expandInstanceAabb(model.geometries[inst.geometryId],
                                               inst, ibMin, ibMax);
                        const float center[3] = {
                            (ibMin[0] + ibMax[0]) * 0.5f,
                            (ibMin[1] + ibMax[1]) * 0.5f,
                            (ibMin[2] + ibMax[2]) * 0.5f,
                        };
                        uint32_t cell[3];
                        if (legacyMorton)
                        {
                            for (int axis = 0; axis < 3; ++axis)
                            {
                                const float t = sceneExtent[axis] > 0.0f
                                    ? (center[axis] - sceneMin[axis]) / sceneExtent[axis] : 0.0f;
                                cell[axis] = static_cast<uint32_t>(std::min(2097151.0f,
                                    std::max(0.0f, t)) * 2097151.0f);
                            }
                            codes[i] = morton3(cell[0], cell[1], cell[2]);
                        }
                        else
                        {
                            for (int axis = 0; axis < 3; ++axis)
                            {
                                if (sceneExtent[axis] > 0.0f)
                                {
                                    const float t = (center[axis] - sceneMin[axis]) / sceneExtent[axis];
                                    const float scaled =
                                        std::min(static_cast<float>(gridRes[axis]) - 1.0f,
                                                 std::max(0.0f, t) * static_cast<float>(gridRes[axis]));
                                    cell[axis] = static_cast<uint32_t>(scaled);
                                }
                                else
                                {
                                    cell[axis] = 0;
                                }
                            }
                            codes[i] = mortonGrid(cell);
                        }
                        order[i] = static_cast<uint32_t>(i);
                    }
                });
            }
            executor.run(fill).wait();
        }
        // Parallel pdqsort from the vendored Taskflow (tf::Taskflow::sort,
        // algorithm/sort.hpp). The comparator reads codes and never mutates
        // them, so concurrent reads are safe; the result is a total order
        // (all codes compared by <, order values unique), hence deterministic.
        {
            tf::Taskflow sortFlow;
            sortFlow.sort(order.begin(), order.end(),
                          [&codes](uint32_t a, uint32_t b) { return codes[a] < codes[b]; });
            executor.run(sortFlow).wait();
        }

        std::vector<fvm::TileRecord> tiles(tileCount);
        for (fvm::TileRecord& tile : tiles)
        {
            tile.minAabb[0] = tile.minAabb[1] = tile.minAabb[2] = 1e30f;
            tile.maxAabb[0] = tile.maxAabb[1] = tile.maxAabb[2] = -1e30f;
        }

        // Colors travel with their instances: model.colors is aligned with
        // the PRE-tile order here, so the same gather keeps the color array
        // aligned with the final instance array.
        std::vector<uint32_t> sortedColors(model.colors.size());
        std::vector<fvm::Instance> sorted(n);
        for (size_t k = 0; k < n; ++k)
        {
            const uint32_t src = order[k];
            fvm::Instance inst = model.instances[src];
            const uint32_t tile = static_cast<uint32_t>(k / kTileSize);
            inst.tileId = tile;

            // Grow the tile AABB by the member's world-space AABB. The
            // transformed local-AABB corners are used instead of a sphere
            // centred on the translation - geometry local frames are not
            // necessarily centred on the instance origin (IFC-derived assets),
            // and a translation-centred bound would not contain the geometry.
            float ibMin[3] = {1e30f, 1e30f, 1e30f};
            float ibMax[3] = {-1e30f, -1e30f, -1e30f};
            if (inst.geometryId < geomCount)
                expandInstanceAabb(model.geometries[inst.geometryId], inst, ibMin, ibMax);
            fvm::TileRecord& rec = tiles[tile];
            for (int c = 0; c < 3; ++c)
            {
                rec.minAabb[c] = std::min(rec.minAabb[c], ibMin[c]);
                rec.maxAabb[c] = std::max(rec.maxAabb[c], ibMax[c]);
            }
            rec.instanceCount = static_cast<uint32_t>(k % kTileSize) + 1;

            if (src < sortedColors.size()) sortedColors[k] = model.colors[src];
            sorted[k] = inst;
        }
        for (size_t t = 0; t < tileCount; ++t)
            tiles[t].instanceOffset = static_cast<uint32_t>(t * kTileSize);

        // Per-tile occlusion proxies: split each tile's instances into a
        // 2x2x2 grid by translation and store one AABB per non-empty cell.
        // A single tile AABB is mostly empty for sparse content (wall slabs,
        // pipe racks), and a screen-space culler sampling that box always
        // hits background - proxies hug the actual instances instead.
        std::vector<fvm::ProxyBox> proxies(tileCount * fvm::kProxiesPerTile);
        for (size_t t = 0; t < tileCount; ++t)
        {
            const fvm::TileRecord& rec = tiles[t];
            const size_t begin = t * kTileSize;
            const size_t end = std::min(n, begin + kTileSize);
            float extent[3];
            for (int c = 0; c < 3; ++c)
                extent[c] = std::max(rec.maxAabb[c] - rec.minAabb[c], 1e-6f);
            for (size_t k = begin; k < end; ++k)
            {
                const fvm::Instance& inst = sorted[k];
                // Proxy geometry must be the transformed local AABB too:
                // cell placement by its center, box extents by its corners.
                float ibMin[3] = {1e30f, 1e30f, 1e30f};
                float ibMax[3] = {-1e30f, -1e30f, -1e30f};
                if (inst.geometryId < geomCount)
                    expandInstanceAabb(model.geometries[inst.geometryId], inst, ibMin, ibMax);
                int cell[3];
                for (int c = 0; c < 3; ++c)
                {
                    const float center = (ibMin[c] + ibMax[c]) * 0.5f;
                    const float u = (center - rec.minAabb[c]) / extent[c];
                    cell[c] = std::min(1, std::max(0, static_cast<int>(u * 2.0f)));
                }
                const size_t proxy = t * fvm::kProxiesPerTile +
                                     static_cast<size_t>(cell[0] + 2 * (cell[1] + 2 * cell[2]));
                fvm::ProxyBox& box = proxies[proxy];
                for (int c = 0; c < 3; ++c)
                {
                    box.min[c] = std::min(box.min[c], ibMin[c]);
                    box.max[c] = std::max(box.max[c], ibMax[c]);
                }
            }
        }
        model.proxies = std::move(proxies);

        // Within each tile, group instances of the same geometry together.
        // The sub-chunked instance pass then issues its atomics to one
        // counter per workgroup instead of scattering short atomic runs over
        // every geometry's counters, which measured ~4x slower per instance
        // on Iris Xe (64 counters x depth ~6 vs one counter the hardware
        // merges). Tile membership is unchanged, so the tile AABBs and the
        // arithmetic addressing of the instance pass stay valid.
        // Colors are a position-indexed side array (unlike properties, which
        // travel via propertyId below), so the SAME permutation must be
        // applied to sortedColors - sorting only the instances silently
        // re-attached colors (including alpha) to other instances.
        for (size_t t = 0; t < tileCount; ++t)
        {
            const size_t begin = t * kTileSize;
            const size_t end = std::min(begin + kTileSize, n);
            std::vector<uint32_t> perm(end - begin);
            for (size_t k = begin; k < end; ++k)
                perm[k - begin] = static_cast<uint32_t>(k - begin);
            std::stable_sort(perm.begin(), perm.end(),
                             [&](uint32_t a, uint32_t b) {
                                 return sorted[begin + a].geometryId <
                                          sorted[begin + b].geometryId;
                             });
            std::vector<fvm::Instance> tileInstances(end - begin);
            std::vector<uint32_t> tileColors(end - begin, 0u);
            for (size_t k = begin; k < end; ++k)
            {
                tileInstances[k - begin] = sorted[begin + perm[k - begin]];
                if (k < sortedColors.size())
                    tileColors[k - begin] = sortedColors[begin + perm[k - begin]];
            }
            std::copy(tileInstances.begin(), tileInstances.end(), sorted.begin() + begin);
            if (sortedColors.size() >= end)
                std::copy(tileColors.begin(), tileColors.end(), sortedColors.begin() + begin);
        }

        model.instances = std::move(sorted);
        model.colors = std::move(sortedColors);
        model.tiles = std::move(tiles);

        // Properties travel with their instances (PARITY_ROADMAP 3.4): the
        // flat blob is re-indexed to the final (tile-ordered,
        // geometry-grouped) instance order and every propertyId is rewritten
        // to its new position, so a future out-of-core build can page the
        // property blob together with its tile instead of keeping a
        // pre-tile-order side table.
        if (model.properties.size() == n)
        {
            std::vector<fvm::PropertyBuild> sortedProps(n);
            for (size_t k = 0; k < n; ++k)
            {
                fvm::Instance& inst = model.instances[k];
                const uint32_t oldProp = inst.propertyId;
                if (oldProp < model.properties.size())
                {
                    sortedProps[k] = std::move(model.properties[oldProp]);
                    inst.propertyId = static_cast<uint32_t>(k);
                }
            }
            model.properties = std::move(sortedProps);
        }

        // The instances moved to new indices; keep the per-instance "tile"
        // property consistent with the new spatial tile id.
        for (fvm::Instance& inst : model.instances)
        {
            if (inst.propertyId >= model.properties.size()) continue;
            for (auto& [key, value] : model.properties[inst.propertyId].values)
            {
                if (key == "tile") value = std::to_string(inst.tileId);
            }
        }

        // Self-check: after the permutation every record must still describe
        // its instance. source_mesh was written from the instance's geometry
        // name at build time, so a mismatch means the gather lost the
        // instance/property pairing.
        for (size_t k = 0; k < n; ++k)
        {
            const fvm::Instance& inst = model.instances[k];
            if (inst.propertyId >= model.properties.size()) continue;
            if (inst.geometryId >= model.geometries.size()) continue;
            const fvm::PropertyBuild& prop = model.properties[inst.propertyId];
            for (const auto& [key, value] : prop.values)
            {
                if (key == "source_mesh" && value != model.geometries[inst.geometryId].name)
                {
                    std::fprintf(stderr, "[fbx2fvm] property permutation broken: "
                                         "instance %zu carries source_mesh=\"%s\" but "
                                         "geometry %u is \"%s\"\n",
                                 k, value.c_str(), inst.geometryId,
                                 model.geometries[inst.geometryId].name.c_str());
                    return 4;
                }
            }
        }

        std::printf("[fbx2fvm] tiles=%zu (size=%zu, %s order)\n",
                    tileCount, kTileSize, legacyMorton ? "normalized morton" : "physical grid");
    }
    else
    {
        // Legacy index buckets, matching the pre-tile behaviour exactly.
        for (size_t i = 0; i < model.instances.size(); ++i)
            model.instances[i].tileId = static_cast<uint32_t>(i / 4096);
    }

    std::string errorText;
    bool written = false;
    {
        // Split from the old "write" bucket, which also contained the chunk
        // merge (now "merge") and Morton tiling (now "tile").
        FVM_SCOPED_TIMER("write");
        // Explicit scene graph section (nodeId/parentId) derived from the
        // source hierarchy chain (node_chain; node_path for older files).
        {
            std::map<std::pair<int32_t, std::string>, int32_t> childToId;
            model.sceneNodes.clear();
            model.sceneNodeNames.clear();
            model.instanceNodeIds.assign(model.instances.size(), -1);
            auto addNode = [&](const std::string& name, int32_t parent) -> int32_t {
                fvm::SceneNodeRecord r{};
                r.parent = parent;
                r.nameOffset = static_cast<uint32_t>(model.sceneNodeNames.size());
                r.nameLen = static_cast<uint32_t>(name.size());
                model.sceneNodeNames.append(name);
                model.sceneNodes.push_back(r);
                return static_cast<int32_t>(model.sceneNodes.size() - 1);
            };
            addNode("(root)", -1);
            for (size_t i = 0; i < model.properties.size(); ++i) {
                // Prefer the explicit source chain (unit-separator joined):
                // it cannot be confused by '/' inside node names. Fall back
                // to splitting node_path for files from older converters.
                std::string full; std::string chainText;
                for (const auto& kv : model.properties[i].values) {
                    if (kv.first == "node_chain") { chainText = kv.second; }
                    else if (kv.first == "node_path") { full = kv.second; }
                }
                if (full.empty() && !model.properties[i].name.empty()) full = model.properties[i].name;
                std::vector<std::string> chain;
                if (!chainText.empty()) {
                    std::string seg;
                    for (char ch : chainText) {
                        if (ch == '\x1f') { if (!seg.empty()) chain.push_back(seg); seg.clear(); }
                        else seg.push_back(ch);
                    }
                    if (!seg.empty()) chain.push_back(seg);
                }
                if (chain.empty()) {
                    std::string seg;
                    for (size_t k = 0; k <= full.size(); ++k) {
                        const bool end = (k == full.size() || full[k] == '/' || full[k] == '\\');
                        if (!end) { seg.push_back(full[k]); continue; }
                        if (!seg.empty()) chain.push_back(seg);
                        seg.clear();
                    }
                }
                int32_t parent = 0;
                for (const std::string& seg : chain) {
                    const auto key = std::make_pair(parent, seg);
                    auto it = childToId.find(key);
                    if (it == childToId.end()) { int32_t id = addNode(seg, parent); childToId[key] = id; parent = id; }
                    else parent = it->second;
                }
                model.instanceNodeIds[i] = parent;
            }
        }
        written = fvm::writeModel(output, model, &errorText);
    }
    if (!written)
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
    // Fine-grained zone table (parse/extract/quantize/instance_collect/
    // instance_build/merge/tile/write) alongside the summary line above.
    fvm::profile::dumpToStdout("fbx2fvm");
    return 0;
}
