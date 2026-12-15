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
#include "converter_texture.h"
#include "fvm_format.h"
#include "hash.h"
#include "instance_math.h"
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
#include <zlib.h>

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <tuple>
#include <numeric>
#include <string>
#include <unordered_map>
#include <vector>

namespace {




// Pack an RGBA color into one uint32 (r in the low byte). Components are
// stored display-referred (sRGB, as authored in the FBX file); the viewer's
// vertex shader does the sRGB->linear conversion, keeping the on-disk data
// byte-comparable with authoring tools.

} // namespace

int main(int argc, char** argv)
{
    if (argc < 3)
    {
        std::fprintf(stderr, "Usage: fbx2fvm <input.fbx> <output.fvm> "
                             "[--instances <count>] [--threads <n>] [--ufbx-threads <n>] "
                             "[--tile-size <n|auto>] [--legacy-morton] [--no-colors] [--no-dedup] [--no-index-dedup] [--split-tris <n>] "
                             "[--manifold-split] [--manifold-min-tris <n>] [--manifold-max-pieces <n>] "
                             "[--no-texture-compress] [--texture-bc1] [--texture-bc7] "
                             "[--texture-max-size <n>]\n");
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
    bool manifoldSplit = false;  // connected-component split before the spatial split
    size_t manifoldMinTris = 512; // components below this merge into one remainder
    size_t manifoldMaxPieces = 64; // cap on large components per source mesh (0 = unlimited)
    bool textureCompress = true;  // zlib-compress texture payloads when smaller
    bool textureBc1 = false;       // encode textures as BC1/DXT1 (format 2)
    bool textureBc7 = false;       // encode textures as BC7 mode 6 (format 3)
    uint32_t textureMaxSize = 0;   // --texture-max-size <n>: downsample larger images (0 = off)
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
        else if (std::string(argv[i]) == "--manifold-split")
            manifoldSplit = true;
        else if (std::string(argv[i]) == "--manifold-min-tris" && i + 1 < argc)
            manifoldMinTris = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::string(argv[i]) == "--manifold-max-pieces" && i + 1 < argc)
            manifoldMaxPieces = std::strtoull(argv[i + 1], nullptr, 10);
        else if (std::string(argv[i]) == "--no-texture-compress")
            textureCompress = false;
        else if (std::string(argv[i]) == "--texture-bc1")
            textureBc1 = true;
        else if (std::string(argv[i]) == "--texture-bc7")
            textureBc7 = true;
        else if (std::string(argv[i]) == "--texture-max-size" && i + 1 < argc)
            textureMaxSize = static_cast<uint32_t>(std::max(0, std::atoi(argv[++i])));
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
    opts.ignore_embedded = false; // embedded textures feed the WIC decoder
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
        // Embedded texture payloads (raw PNG/JPEG bytes) ufbx exposes; the
        // converter's WIC decoder reads them in the texture stage below.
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
    // Vertex colors have no slot in the FVM vertex stream (only per-instance
    // and per-face RGBA8 colors exist). Warn once instead of silently
    // dropping authored data.
    size_t vertexColorMeshes = 0;
    for (size_t i = 0; i < scene->meshes.count; ++i)
        if (scene->meshes[i]->vertex_color.exists) ++vertexColorMeshes;
    if (vertexColorMeshes > 0)
        std::fprintf(stderr, "[fbx2fvm] warning: %zu mesh(es) carry vertex colors; "
                             "the FVM vertex stream has no color attribute (dropped)\n",
                     vertexColorMeshes);
    const auto t2 = std::chrono::high_resolution_clock::now();

    // --- Stage 2: expand split pieces + quantize (parallel over pieces) ------
    // Material split (per-face material): always on when a mesh has multiple
    // face materials, so each geometry maps to one material. Spatial split is
    // optional (--split-tris) and runs after material split.
    struct Piece { RawMesh mesh; size_t sourceMesh = 0; };
    std::vector<Piece> pieces;
    pieces.reserve(scene->meshes.count);
    size_t materialSplitCount = 0;
    size_t componentSplitCount = 0;
    size_t componentSplitMeshes = 0;
    {
        FVM_SCOPED_TIMER("component_split");
        for (size_t i = 0; i < scene->meshes.count; ++i)
        {
            if (raw[i].indices.empty()) continue;
            std::vector<RawMesh> byMat = splitByMaterial(std::move(raw[i]));
            if (byMat.size() > 1) materialSplitCount += byMat.size() - 1;
            for (auto& m : byMat)
            {
                std::vector<RawMesh> comps;
                if (manifoldSplit)
                    comps = splitByComponents(std::move(m), manifoldMinTris, manifoldMaxPieces);
                else
                    comps.push_back(std::move(m));
                if (comps.size() > 1)
                {
                    componentSplitCount += comps.size() - 1;
                    ++componentSplitMeshes;
                }
                for (auto& c : comps)
                {
                    std::vector<RawMesh> split = splitRawMesh(std::move(c), splitTris);
                    for (auto& s : split) pieces.push_back({std::move(s), i});
                }
            }
        }
    }
    if (materialSplitCount > 0)
        std::printf("[fbx2fvm] material split: +%zu pieces from per-face materials\n", materialSplitCount);
    if (manifoldSplit)
        std::printf("[fbx2fvm] component split: %zu meshes -> +%zu pieces "
                    "(minTris=%zu maxPieces=%zu)\n",
                    componentSplitMeshes, componentSplitCount,
                    manifoldMinTris, manifoldMaxPieces);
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
            const auto contentHash = [](const fvm::GeometryBuild& gb) {
                uint64_t h = fvm::kFnv1aOffset;
                h = fvm::fnv1aAppend(h, gb.min, sizeof(gb.min));
                h = fvm::fnv1aAppend(h, gb.extent, sizeof(gb.extent));
                h = fvm::fnv1aAppend(h, gb.positions.data(), gb.positions.size() * sizeof(int16_t));
                h = fvm::fnv1aAppend(h, gb.normals.data(), gb.normals.size() * sizeof(int8_t));
                h = fvm::fnv1aAppend(h, gb.indices.data(), gb.indices.size() * sizeof(uint32_t));
                h = fvm::fnv1aAppend(h, gb.triColors.data(), gb.triColors.size() * sizeof(uint32_t));
                // UV seams: same position/normal can carry different UVs.
                h = fvm::fnv1aAppend(h, gb.uvs.data(), gb.uvs.size() * sizeof(float));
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
    // Chunked parallel node traversal lives in converter_instances.cpp; the
    // chunk order reproduces the serial traversal's element order exactly.
    std::vector<InstanceSource> sources;
    InstanceSourceStats sourceStats;
    collectInstanceSources(scene, meshToGeometry, nameToGeometry, geometries,
                           extractColors, executor, sources, &sourceStats);
    const size_t mirroredNodes = sourceStats.mirroredNodes;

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

    // Texture table: entry 0 is the reserved "no texture" record; decoded
    // images start at id 1. WIC handles embedded PNG/JPEG payloads and
    // external files; identical pixel content is deduplicated so a texture
    // referenced by several materials is uploaded once.
    std::vector<uint32_t> materialTexture(scene->materials.count, 0);
    std::vector<uint32_t> materialNormalTexture(scene->materials.count, 0);
    {
        FVM_SCOPED_TIMER("textures");
        // Entry 0 is the reserved "no texture" record; it is only materialized
        // once a real texture is added, so untextured models keep their exact
        // previous output bytes (no texture sections at all).
        bool textureTableStarted = false;
        std::unordered_map<const ufbx_texture*, uint32_t> textureIds;
        std::unordered_map<uint64_t, std::vector<uint32_t>> pixelBuckets;
        const std::filesystem::path inputDir =
            std::filesystem::path(input).parent_path();
        size_t decoded = 0, failed = 0, embedded = 0, external = 0;

        auto decodeFailure = [&](const ufbx_texture* tex, const std::string& why) {
            ++failed;
            std::string name(tex->name.data ? tex->name.data : "", tex->name.length);
            std::fprintf(stderr, "[fbx2fvm] texture '%s' skipped: %s\n",
                         name.c_str(), why.c_str());
        };

        auto resolveTexture = [&](const ufbx_texture* tex) -> uint32_t {
            const auto cached = textureIds.find(tex);
            if (cached != textureIds.end()) return cached->second;

            fvmconv::DecodedImage image;
            std::string error;
            bool ok = false;
            if (tex->content.data && tex->content.size > 0)
            {
                ok = fvmconv::decodeImageMemory(tex->content.data,
                                                tex->content.size, &image, &error);
                if (ok) ++embedded;
            }
            else
            {
                const std::string relative(tex->relative_filename.data,
                                           tex->relative_filename.length);
                const std::string absolute(tex->absolute_filename.data,
                                           tex->absolute_filename.length);
                std::error_code ec;
                std::filesystem::path path;
                if (!absolute.empty() && std::filesystem::exists(absolute, ec))
                    path = absolute;
                else if (!relative.empty())
                {
                    const std::filesystem::path candidate = inputDir / relative;
                    if (std::filesystem::exists(candidate, ec)) path = candidate;
                    else if (std::filesystem::exists(relative, ec)) path = relative;
                }
                if (path.empty())
                {
                    // Fallback: look for the same file name in a "textures"
                    // folder next to the FBX. Authoring files often reference
                    // another machine's project tree (e.g. Unity SponzaHDRP);
                    // the collected maps live beside the asset instead.
                    const std::filesystem::path byName =
                        inputDir / "textures" / std::filesystem::path(relative).filename();
                    if (std::filesystem::exists(byName, ec)) path = byName;
                }
                if (path.empty())
                    error = "external file not found: " + relative;
                else
                {
                    ok = fvmconv::decodeImageFile(path.string(), &image, &error);
                    if (ok) ++external;
                }
            }
            if (!ok)
            {
                decodeFailure(tex, error);
                textureIds[tex] = 0;
                return 0;
            }
            // Optional downsample (--texture-max-size): box-average integer
            // factors so large source maps do not blow up the FVM/VRAM.
            if (textureMaxSize > 0)
            {
                const uint32_t maxDim = std::max(image.width, image.height);
                if (maxDim > textureMaxSize)
                {
                    const uint32_t scale = (maxDim + textureMaxSize - 1) / textureMaxSize;
                    const uint32_t nw = std::max(1u, image.width / scale);
                    const uint32_t nh = std::max(1u, image.height / scale);
                    std::vector<uint8_t> dst(static_cast<size_t>(nw) * nh * 4, 255);
                    for (uint32_t y = 0; y < nh; ++y)
                    {
                        for (uint32_t x = 0; x < nw; ++x)
                        {
                            uint32_t sum[4] = {0, 0, 0, 0};
                            uint32_t n = 0;
                            for (uint32_t sy = y * scale; sy < (y + 1) * scale && sy < image.height; ++sy)
                            {
                                for (uint32_t sx = x * scale; sx < (x + 1) * scale && sx < image.width; ++sx)
                                {
                                    const uint8_t* p = &image.rgba[(static_cast<size_t>(sy) * image.width + sx) * 4];
                                    sum[0] += p[0]; sum[1] += p[1]; sum[2] += p[2]; sum[3] += p[3];
                                    ++n;
                                }
                            }
                            uint8_t* d = &dst[(static_cast<size_t>(y) * nw + x) * 4];
                            for (int c = 0; c < 4; ++c)
                                d[c] = static_cast<uint8_t>((sum[c] + n / 2) / std::max(1u, n));
                        }
                    }
                    image.width = nw;
                    image.height = nh;
                    image.rgba.swap(dst);
                }
            }

            uint64_t hash = fvm::kFnv1aOffset;
            hash = fvm::fnv1aAppend(hash, &image.width, sizeof(image.width));
            hash = fvm::fnv1aAppend(hash, &image.height, sizeof(image.height));
            hash = fvm::fnv1aAppend(hash, image.rgba.data(), image.rgba.size());
            auto& bucket = pixelBuckets[hash];
            // Exact content comparison against the stored payload: raw entries
            // compare directly, zlib entries are inflated first (only reached
            // on a hash match, so the cost is negligible).
            auto sameContent = [&](const fvm::TextureRecord& rec) {
                if (rec.width != image.width || rec.height != image.height)
                    return false;
                const uint8_t* stored = model.textureData.data() + rec.dataOffset;
                if (rec.format == 0)
                    return rec.dataBytes == image.rgba.size() &&
                           std::memcmp(stored, image.rgba.data(), image.rgba.size()) == 0;
                if (rec.format == 2 || rec.format == 3)
                {
                    // Deterministic encoders: identical pixels produce
                    // identical blocks, so a byte compare is exact.
                    std::vector<uint8_t> blocks;
                    const bool ok = rec.format == 2
                        ? fvmconv::encodeBc1(image.width, image.height, image.rgba, &blocks)
                        : fvmconv::encodeBc7(image.width, image.height, image.rgba, &blocks);
                    if (!ok) return false;
                    return rec.dataBytes == blocks.size() &&
                           std::memcmp(stored, blocks.data(), blocks.size()) == 0;
                }
                if (rec.format != 1) return false;
                std::vector<uint8_t> inflated(image.rgba.size());
                uLongf dstLen = static_cast<uLongf>(inflated.size());
                if (::uncompress(inflated.data(), &dstLen, stored, rec.dataBytes) != Z_OK ||
                    dstLen != inflated.size())
                    return false;
                return std::memcmp(inflated.data(), image.rgba.data(), inflated.size()) == 0;
            };
            for (uint32_t id : bucket)
            {
                if (sameContent(model.textures[id]))
                {
                    textureIds[tex] = id;
                    return id;
                }
            }
            // Store zlib-compressed when it actually shrinks (TextureRecord
            // format 1): a 2K RGBA8 texture is 16 MB raw. The viewer inflates
            // it transparently at upload. --texture-bc1 encodes BC1/DXT1
            // blocks instead (format 2, 1/8 of raw or 1/6 of RGB): the viewer
            // uploads them into the compressed texture array.
            const uint8_t* payload = image.rgba.data();
            size_t payloadBytes = image.rgba.size();
            uint32_t payloadFormat = 0;
            std::vector<uint8_t> bc1;
            std::vector<uint8_t> bc7;
            std::vector<uint8_t> packed;
            if (textureBc7 && fvmconv::encodeBc7(image.width, image.height,
                                                image.rgba, &bc7))
            {
                payload = bc7.data();
                payloadBytes = bc7.size();
                payloadFormat = 3;
            }
            else if (textureBc1 && fvmconv::encodeBc1(image.width, image.height,
                                                     image.rgba, &bc1))
            {
                payload = bc1.data();
                payloadBytes = bc1.size();
                payloadFormat = 2;
            }
            else if (textureCompress)
            {
                uLongf bound = compressBound(static_cast<uLong>(image.rgba.size()));
                packed.resize(bound);
                if (::compress2(packed.data(), &bound, image.rgba.data(),
                                static_cast<uLong>(image.rgba.size()),
                                Z_BEST_SPEED) == Z_OK &&
                    bound + 64 < image.rgba.size())
                {
                    packed.resize(bound);
                    payload = packed.data();
                    payloadBytes = packed.size();
                    payloadFormat = 1;
                }
            }
            if (model.textureData.size() + payloadBytes >
                static_cast<size_t>(UINT32_MAX))
            {
                decodeFailure(tex, "texture data exceeds 4 GB");
                textureIds[tex] = 0;
                return 0;
            }
            if (!textureTableStarted)
            {
                model.textures.push_back(fvm::TextureRecord{}); // id 0 = none
                textureTableStarted = true;
            }
            fvm::TextureRecord rec;
            rec.width = image.width;
            rec.height = image.height;
            rec.dataOffset = static_cast<uint32_t>(model.textureData.size());
            rec.dataBytes = static_cast<uint32_t>(payloadBytes);
            rec.format = payloadFormat;
            // Alpha presence is recorded here because a compressed payload
            // (BC1/BC7) cannot be scanned cheaply later.
            for (size_t a = 3; a < image.rgba.size(); a += 4)
                if (image.rgba[a] < 255u) { rec.flags |= 1u; break; }
            const uint32_t id = static_cast<uint32_t>(model.textures.size());
            model.textures.push_back(rec);
            model.textureData.insert(model.textureData.end(),
                                     payload, payload + payloadBytes);
            bucket.push_back(id);
            textureIds[tex] = id;
            ++decoded;
            return id;
        };

        for (size_t mi = 0; mi < scene->materials.count; ++mi)
        {
            const ufbx_material* mat = scene->materials.data[mi];
            if (!mat) continue;
            const ufbx_texture* tex = mat->pbr.base_color.texture;
            if (!tex) tex = mat->fbx.diffuse_color.texture;
            if (tex) materialTexture[mi] = resolveTexture(tex);
            // Normal map (same texture table/pool): perturbed shading in the
            // fragment stage. Base color is optional; either map can exist.
            if (const ufbx_texture* ntex = mat->pbr.normal_map.texture)
                materialNormalTexture[mi] = resolveTexture(ntex);
        }
        size_t bc1Entries = 0, bc7Entries = 0;
        for (const auto& rec : model.textures)
        {
            if (rec.format == 2) ++bc1Entries;
            else if (rec.format == 3) ++bc7Entries;
        }
        std::printf("[fbx2fvm] textures: decoded=%zu failed=%zu embedded=%zu "
                    "external=%zu table=%zu bytes=%zu bc1=%zu bc7=%zu\n",
                    decoded, failed, embedded, external,
                    model.textures.empty() ? 0 : model.textures.size() - 1,
                    model.textureData.size(), bc1Entries, bc7Entries);
    }

    // Material table: one record per distinct (face color, texture) pair,
    // referenced from GeometryBuild.materialId. Entry 0 is the default
    // material. The source ufbx material index on each geometry selects the
    // texture; the face color remains the base tint.
    {
        std::map<std::tuple<uint32_t, uint32_t, uint32_t>, uint32_t> keyToMaterial;
        keyToMaterial[{0xffffffffu, 0u, 0u}] = 0; // default (white, untextured)
        model.materials.push_back(fvm::MaterialRecord{});
        for (auto& g : model.geometries)
        {
            const uint32_t c = g.triColors.empty() ? 0xffffffffu : g.triColors[0];
            uint32_t textureId = 0;
            uint32_t normalTextureId = 0;
            if (g.materialIndex >= 0 &&
                static_cast<size_t>(g.materialIndex) < materialTexture.size())
            {
                textureId = materialTexture[g.materialIndex];
                normalTextureId = materialNormalTexture[g.materialIndex];
            }
            const auto key = std::make_tuple(c, textureId, normalTextureId);
            auto it = keyToMaterial.find(key);
            if (it == keyToMaterial.end())
            {
                fvm::MaterialRecord m;
                m.baseColor[0] = static_cast<float>((c >> 0) & 0xffu) / 255.0f;
                m.baseColor[1] = static_cast<float>((c >> 8) & 0xffu) / 255.0f;
                m.baseColor[2] = static_cast<float>((c >> 16) & 0xffu) / 255.0f;
                m.baseColor[3] = static_cast<float>((c >> 24) & 0xffu) / 255.0f;
                m.textureId = textureId;
                m.normalTextureId = normalTextureId;
                it = keyToMaterial.emplace(
                    key, static_cast<uint32_t>(model.materials.size())).first;
                model.materials.push_back(m);
            }
            g.materialId = it->second;
        }
        std::printf("[fbx2fvm] materials: %zu (face colors + textures)\n",
                    model.materials.size());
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

    // Source-native ids: ufbx gives every node a unique element id. Index by
    // the same chain the instances carry (segments joined with the unit
    // separator) so the scene-node table can attach the id. Must run before
    // the scene is freed - the node block below only has path strings.
    struct SourceNodeInfo
    {
        uint64_t id = 0;
        uint32_t type = 0;
        float translation[3] = {0, 0, 0};
        float scale[3] = {1, 1, 1};
        float rotation[4] = {0, 0, 0, 1};
    };
    std::map<std::string, SourceNodeInfo> chainSourceId;
    if (scene)
    {
        for (size_t ni = 0; ni < scene->nodes.count; ++ni)
        {
            const ufbx_node* n = scene->nodes.data[ni];
            if (!n) continue;
            std::vector<std::string> segs;
            for (const ufbx_node* k = n; k; k = k->parent)
                segs.push_back(k->name.length
                    ? std::string(k->name.data, k->name.length)
                    : std::string());
            if (segs.empty()) continue;
            std::string key;
            for (auto it = segs.rbegin(); it != segs.rend(); ++it)
            {
                if (!key.empty()) key.push_back('\x1f');
                key += *it;
            }
            SourceNodeInfo info;
            info.id = static_cast<uint64_t>(n->element_id);
            info.type = static_cast<uint32_t>(n->attrib_type);
            info.translation[0] = static_cast<float>(n->local_transform.translation.x);
            info.translation[1] = static_cast<float>(n->local_transform.translation.y);
            info.translation[2] = static_cast<float>(n->local_transform.translation.z);
            info.scale[0] = static_cast<float>(n->local_transform.scale.x);
            info.scale[1] = static_cast<float>(n->local_transform.scale.y);
            info.scale[2] = static_cast<float>(n->local_transform.scale.z);
            info.rotation[0] = static_cast<float>(n->local_transform.rotation.x);
            info.rotation[1] = static_cast<float>(n->local_transform.rotation.y);
            info.rotation[2] = static_cast<float>(n->local_transform.rotation.z);
            info.rotation[3] = static_cast<float>(n->local_transform.rotation.w);
            chainSourceId.emplace(key, info);
        }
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
    // All-closed is a strong condition: every piece of every mesh is
    // watertight, so backface culling can never reveal a hole.
    {
        bool allClosed = !model.geometries.empty();
        for (const auto& g : model.geometries)
            if (g.closed == false) { allClosed = false; break; }
        if (allClosed) model.header.flags |= fvm::kFlagAllClosed;
    }
    if (!model.colors.empty()) model.header.flags |= fvm::kFlagHasColors;

    if (!buildTiles(model, tileSize, autoTileSize, legacyMorton, executor))
        return 4;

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
            size_t nodesWithSourceId = 0;
            auto addNode = [&](const std::string& name, int32_t parent,
                               const std::string& chainKey) -> int32_t {
                fvm::SceneNodeRecord r{};
                r.parent = parent;
                r.nameOffset = static_cast<uint32_t>(model.sceneNodeNames.size());
                r.nameLen = static_cast<uint32_t>(name.size());
                const auto srcIt = chainSourceId.find(chainKey);
                if (srcIt != chainSourceId.end())
                {
                    r.sourceId = srcIt->second.id;
                    r.sourceType = srcIt->second.type;
                    for (int c = 0; c < 3; ++c)
                    {
                        r.translation[c] = srcIt->second.translation[c];
                        r.scale[c] = srcIt->second.scale[c];
                    }
                    for (int c = 0; c < 4; ++c) r.rotation[c] = srcIt->second.rotation[c];
                    ++nodesWithSourceId;
                }
                model.sceneNodeNames.append(name);
                model.sceneNodes.push_back(r);
                return static_cast<int32_t>(model.sceneNodes.size() - 1);
            };
            addNode("(root)", -1, std::string());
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
                std::string chainKey;
                for (const std::string& seg : chain) {
                    if (!chainKey.empty()) chainKey.push_back('\x1f');
                    chainKey += seg;
                    const auto key = std::make_pair(parent, seg);
                    auto it = childToId.find(key);
                    if (it == childToId.end()) { int32_t id = addNode(seg, parent, chainKey); childToId[key] = id; parent = id; }
                    else parent = it->second;
                }
                model.instanceNodeIds[i] = parent;
            }
            std::fprintf(stderr, "[fbx2fvm] scene nodes: %zu (source ids %zu)\n",
                         model.sceneNodes.size(), nodesWithSourceId);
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
