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

ufbx_vec3 getPosition(const ufbx_mesh* mesh, uint32_t corner)
{
    // ufbx.h: attrib indices are "indexed up to ufbx_mesh.num_indices",
    // i.e. CORNER space - pass the per-corner index directly. The old code
    // passed vertex_indices[corner] here, a VERTEX index, and read a
    // per-corner array with it: positions came from arbitrary other corners,
    // which is what scrambled every real model's faces.
    if (mesh->vertex_position.exists && mesh->vertex_position.indices.count > corner)
        return mesh->vertex_position.values[mesh->vertex_position.indices[corner]];
    if (mesh->vertex_indices.count > corner)
        return mesh->vertices[mesh->vertex_indices[corner]];
    return ufbx_vec3{0, 0, 0};
}

ufbx_vec3 getNormal(const ufbx_mesh* mesh, uint32_t corner)
{
    // Same corner space as positions. The loader always generates normals
    // (ufbx_load_opts.generate_missing_normals), so the face-fallback the
    // old signature carried was dead code built on a wrong index space.
    if (mesh->vertex_normal.exists && mesh->vertex_normal.indices.count > corner)
        return mesh->vertex_normal.values[mesh->vertex_normal.indices[corner]];
    return ufbx_vec3{0, 1, 0};
}

void finalizeMesh(RawMesh& dst);

// Spatial split: large meshes become N sub-meshes with tighter AABBs so tile
// culling/Hi-Z can reject parts independently (roadmap P1). Recursive 2x2x2
// (by triangle centroid) up to depth 3, so the maxTris bound actually holds
// for concentrated meshes instead of stopping after one level.
std::vector<RawMesh> splitRawMeshDepth(RawMesh src, size_t maxTris, int depth)
{
    const size_t triCount = src.indices.size() / 3;
    if (maxTris == 0 || triCount <= maxTris) return {std::move(src)};

    float minP[3] = {src.min[0], src.min[1], src.min[2]};
    float maxP[3] = {src.max[0], src.max[1], src.max[2]};
    float extent[3] = {maxP[0]-minP[0], maxP[1]-minP[1], maxP[2]-minP[2]};
    for (int i=0;i<3;++i) if (extent[i] <= 0.0f) extent[i] = 1.0f;

    std::vector<RawMesh> buckets(8);
    for (auto& b : buckets) { b.name = src.name; b.materialIndex = src.materialIndex; b.min[0]=b.min[1]=b.min[2]=1e30f; b.max[0]=b.max[1]=b.max[2]=-1e30f; }

    for (size_t t = 0; t < triCount; ++t)
    {
        const uint32_t ia = src.indices[t*3+0];
        const uint32_t ib = src.indices[t*3+1];
        const uint32_t ic = src.indices[t*3+2];
        float cx = (src.positions[ia*3+0] + src.positions[ib*3+0] + src.positions[ic*3+0]) / 3.0f;
        float cy = (src.positions[ia*3+1] + src.positions[ib*3+1] + src.positions[ic*3+1]) / 3.0f;
        float cz = (src.positions[ia*3+2] + src.positions[ib*3+2] + src.positions[ic*3+2]) / 3.0f;
        int bx = std::min(1, std::max(0, int((cx - minP[0]) / extent[0] * 2.0f)));
        int by = std::min(1, std::max(0, int((cy - minP[1]) / extent[1] * 2.0f)));
        int bz = std::min(1, std::max(0, int((cz - minP[2]) / extent[2] * 2.0f)));
        RawMesh& b = buckets[bx + by*2 + bz*4];
        auto pushV = [&](uint32_t idx) -> uint32_t {
            uint32_t ni = static_cast<uint32_t>(b.positions.size() / 3);
            b.positions.push_back(src.positions[idx*3+0]);
            b.positions.push_back(src.positions[idx*3+1]);
            b.positions.push_back(src.positions[idx*3+2]);
            b.normals.push_back(src.normals[idx*3+0]);
            b.normals.push_back(src.normals[idx*3+1]);
            b.normals.push_back(src.normals[idx*3+2]);
            if (idx * 2 + 1 < src.uvs.size())
            {
                b.uvs.push_back(src.uvs[idx*2+0]);
                b.uvs.push_back(src.uvs[idx*2+1]);
            }
            else
            {
                b.uvs.push_back(0.0f);
                b.uvs.push_back(0.0f);
            }
            for (int k=0;k<3;++k){ b.min[k]=std::min(b.min[k], b.positions[ni*3+k]); b.max[k]=std::max(b.max[k], b.positions[ni*3+k]); }
            return ni;
        };
        b.indices.push_back(pushV(ia));
        b.indices.push_back(pushV(ib));
        b.indices.push_back(pushV(ic));
        if (t < src.triColors.size()) b.triColors.push_back(src.triColors[t]);
    }

    std::vector<RawMesh> out;
    out.reserve(8);
    for (auto& b : buckets)
    {
        if (b.indices.empty()) continue;
        b.degenerate = 0;
        b.flipped = 0;
        b.edges.clear();
        // recompute edges/orientation on the split piece (boundary edges at the
        // split plane are intentional: they make the split visible in edge mode,
        // but the triangles themselves are unchanged).
        finalizeMesh(b);
        if (depth < 3 && b.indices.size() / 3 > maxTris)
        {
            std::vector<RawMesh> sub = splitRawMeshDepth(std::move(b), maxTris, depth + 1);
            for (auto& piece : sub) out.push_back(std::move(piece));
        }
        else
        {
            out.push_back(std::move(b));
        }
    }
    if (out.empty()) out.push_back(std::move(src));
    return out;
}

std::vector<RawMesh> splitRawMesh(RawMesh src, size_t maxTris)
{
    return splitRawMeshDepth(std::move(src), maxTris, 0);
}

// Split by per-triangle material index (per-face material). Preserves
// material grouping so each resulting geometry maps to one material color.
std::vector<RawMesh> splitByMaterial(RawMesh src)
{
    if (src.triMaterial.empty()) return {std::move(src)};
    bool multi = false;
    for (size_t i = 1; i < src.triMaterial.size(); ++i) { if (src.triMaterial[i] != src.triMaterial[0]) { multi = true; break; } }
    if (!multi)
    {
        src.materialIndex = static_cast<int32_t>(src.triMaterial.empty() ? -1 : src.triMaterial[0]);
        return {std::move(src)};
    }
    std::map<uint32_t, RawMesh> buckets;
    const size_t triCount = src.indices.size() / 3;
    for (size_t t = 0; t < triCount; ++t)
    {
        const uint32_t mat = (t < src.triMaterial.size()) ? src.triMaterial[t] : 0u;
        RawMesh& b = buckets[mat];
        if (b.positions.empty())
        {
            b.name = src.name;
            b.materialIndex = static_cast<int32_t>(mat);
            b.min[0]=b.min[1]=b.min[2]=1e30f; b.max[0]=b.max[1]=b.max[2]=-1e30f;
        }
        auto pushV = [&](uint32_t idx) -> uint32_t {
            uint32_t ni = static_cast<uint32_t>(b.positions.size() / 3);
            b.positions.push_back(src.positions[idx*3+0]);
            b.positions.push_back(src.positions[idx*3+1]);
            b.positions.push_back(src.positions[idx*3+2]);
            b.normals.push_back(src.normals[idx*3+0]);
            b.normals.push_back(src.normals[idx*3+1]);
            b.normals.push_back(src.normals[idx*3+2]);
            if (idx * 2 + 1 < src.uvs.size())
            {
                b.uvs.push_back(src.uvs[idx*2+0]);
                b.uvs.push_back(src.uvs[idx*2+1]);
            }
            else
            {
                b.uvs.push_back(0.0f);
                b.uvs.push_back(0.0f);
            }
            for (int k=0;k<3;++k){ b.min[k]=std::min(b.min[k], b.positions[ni*3+k]); b.max[k]=std::max(b.max[k], b.positions[ni*3+k]); }
            return ni;
        };
        const uint32_t ia = src.indices[t*3+0], ib = src.indices[t*3+1], ic = src.indices[t*3+2];
        b.indices.push_back(pushV(ia));
        b.indices.push_back(pushV(ib));
        b.indices.push_back(pushV(ic));
        b.triMaterial.push_back(mat);
        if (t < src.triColors.size()) b.triColors.push_back(src.triColors[t]);
    }
    std::vector<RawMesh> out;
    out.reserve(buckets.size());
    for (auto& kv : buckets)
    {
        RawMesh& b = kv.second;
        if (b.indices.empty()) continue;
        b.edges.clear();
        finalizeMesh(b);
        out.push_back(std::move(b));
    }
    if (out.empty()) { src.materialIndex = -1; out.push_back(std::move(src)); }
    return out;
}

uint32_t materialColor(const ufbx_material* mat);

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
        const uint32_t faceMat = (src->face_material.count > f) ? src->face_material.data[f] : 0u;
        uint32_t faceColor = 0xffffffffu;
        if (src->face_material.count > f)
        {
            const int32_t mi = src->face_material.data[f];
            if (mi >= 0 && (size_t)mi < src->materials.count && src->materials.data[mi])
                faceColor = materialColor(src->materials.data[mi]);
        }
        else if (src->materials.count > 0 && src->materials.data[0])
        {
            faceColor = materialColor(src->materials.data[0]);
        }
        const size_t needed = (face.num_indices - 2) * 3;
        if (triangles.size() < needed) triangles.resize(needed);
        // ufbx_triangulate_face returns the number of TRIANGLES; each
        // triangle is 3 indices into corner space (indices into
        // mesh->vertex_indices). Triangle -> 1, quad -> 2, ngon -> n - 2.
        uint32_t emitted = ufbx_triangulate_face(triangles.data(), triangles.size(), src, face);
        if (emitted == 0)
        {
            // Triangulation declined. Fan-triangulate in the SAME corner
            // space the main path uses. The previous fallback wrote
            // vertex-space indices here, which the loop below dereferenced
            // through vertex_indices[] a second time - scrambled geometry on
            // every mesh that hit this path.
            const uint32_t fanTris = face.num_indices - 2;
            for (uint32_t k = 0; k < fanTris; ++k)
            {
                triangles[(k + 0) * 3 + 0] = face.index_begin + 0;
                triangles[(k + 0) * 3 + 1] = face.index_begin + k + 1;
                triangles[(k + 0) * 3 + 2] = face.index_begin + k + 2;
            }
            emitted = fanTris;
        }
        // The old code treated `emitted` as an index count for ngons
        // (emitted >= 3), which truncated every polygon with 5+ corners to
        // its first triangle - the missing / scrambled faces reported on
        // real models. The correct count is emitted * 3 indices.
        const uint32_t used = emitted * 3;
        for (uint32_t t = 0; t + 2 < used; t += 3)
        {
            // Mesh conditioning (roadmap 3.2): collect the triangle first,
            // THEN decide its fate. Degenerate triangles (zero-area slivers)
            // break backface culling and the pick pass; triangles wound
            // against their shading normals make culling cull the front.
            float p[3][3];
            float n[3][3];
            float uv[3][2];
            const bool hasUv = src->vertex_uv.exists;
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t corner = triangles[t + k];
                const ufbx_vec3 pos = getPosition(src, corner);
                const ufbx_vec3 nor = getNormal(src, corner);
                p[k][0] = static_cast<float>(pos.x);
                p[k][1] = static_cast<float>(pos.y);
                p[k][2] = static_cast<float>(pos.z);
                n[k][0] = static_cast<float>(nor.x);
                n[k][1] = static_cast<float>(nor.y);
                n[k][2] = static_cast<float>(nor.z);
                // UVs are per corner (same index space as positions).
                const ufbx_vec2 tuv =
                    (hasUv && src->vertex_uv.indices.count > corner)
                        ? src->vertex_uv.values[src->vertex_uv.indices[corner]]
                        : ufbx_vec2{0.0f, 0.0f};
                uv[k][0] = static_cast<float>(tuv.x);
                uv[k][1] = static_cast<float>(tuv.y);
            }

            const float e1x = p[1][0] - p[0][0], e1y = p[1][1] - p[0][1], e1z = p[1][2] - p[0][2];
            const float e2x = p[2][0] - p[0][0], e2y = p[2][1] - p[0][1], e2z = p[2][2] - p[0][2];
            const float gx = e1y * e2z - e1z * e2y;
            const float gy = e1z * e2x - e1x * e2z;
            const float gz = e1x * e2y - e1y * e2x;
            const float crossLen2 = gx * gx + gy * gy + gz * gz;
            const float edge1 = e1x * e1x + e1y * e1y + e1z * e1z;
            const float edge2 = (p[2][0] - p[1][0]) * (p[2][0] - p[1][0])
                              + (p[2][1] - p[1][1]) * (p[2][1] - p[1][1])
                              + (p[2][2] - p[1][2]) * (p[2][2] - p[1][2]);
            const float longestEdge2 = std::max(edge1, edge2);
            // Relative epsilon: a triangle whose area is under (1e-5 * edge)^2
            // is invisible at any useful zoom and would only hurt rasterization
            // order (the area/edge ratio is what matters, not absolute size).
            // crossLen2 is |cross|^2 ~ L^4 while longestEdge2 ~ L^2, so the
            // threshold needs longestEdge2 SQUARED to stay dimensionless -
            // the old form drifted with scene scale (mm scenes kept slivers,
            // metre scenes dropped legitimate small triangles).
            if (crossLen2 <= 1e-10f * longestEdge2 * longestEdge2)
            {
                ++dst->degenerate;
                continue;
            }

            // Unify winding with the shading normal: the FBX normal is the
            // authoring-side truth for "outside". If the geometric normal
            // disagrees, flip the triangle (swap corners 1/2, normals along).
            const float nx = n[0][0] + n[1][0] + n[2][0];
            const float ny = n[0][1] + n[1][1] + n[2][1];
            const float nz = n[0][2] + n[1][2] + n[2][2];
            if (nx * gx + ny * gy + nz * gz < 0.0f)
            {
                std::swap(p[1], p[2]);
                std::swap(n[1], n[2]);
                std::swap(uv[1], uv[2]);
                ++dst->flipped;
            }

            for (int k = 0; k < 3; ++k)
            {
                dst->positions.push_back(p[k][0]);
                dst->positions.push_back(p[k][1]);
                dst->positions.push_back(p[k][2]);
                dst->normals.push_back(n[k][0]);
                dst->normals.push_back(n[k][1]);
                dst->normals.push_back(n[k][2]);
                dst->uvs.push_back(uv[k][0]);
                dst->uvs.push_back(uv[k][1]);
                dst->indices.push_back(static_cast<uint32_t>(dst->positions.size() / 3 - 1));
                dst->min[0] = std::min(dst->min[0], p[k][0]);
                dst->min[1] = std::min(dst->min[1], p[k][1]);
                dst->min[2] = std::min(dst->min[2], p[k][2]);
                dst->max[0] = std::max(dst->max[0], p[k][0]);
                dst->max[1] = std::max(dst->max[1], p[k][1]);
                dst->max[2] = std::max(dst->max[2], p[k][2]);
            }
            dst->triMaterial.push_back(faceMat);
            dst->triColors.push_back(faceColor);
        }
    }

    finalizeMesh(*dst);
}

// Orientation fix + feature edges for a raw mesh (shared by extract and split).
void finalizeMesh(RawMesh& dst)
{
    // Whole-mesh orientation for CLOSED meshes: the per-triangle pass above
    // aligns winding with the SHADING normals, but IFC exporters can hand
    // over an entire solid with consistently INWARD normals (measured: 1,282
    // closed geometries on Dordrecht). Winding and normals then agree, so
    // nothing flips, and backface culling would hide the element from
    // outside. Signed volume is only meaningful for a closed surface, so
    // first verify manifoldness on position values (the corner stream is
    // unindexed): every undirected edge must appear exactly twice. Closed
    // meshes with negative volume are reversed and their normals negated;
    // open sheets are left untouched.
    if (dst.indices.empty()) return;
    {
        // Position-unique ids. The corner stream is unindexed, so adjacency -
        // both the closed-mesh orientation check and feature-edge extraction -
        // is derived from identical positions, not from the index buffer.
        std::unordered_map<std::uint64_t, std::uint32_t> uniquePositions;
        std::vector<std::uint32_t> posIds(dst.indices.size());
        std::vector<std::uint32_t> repVertex;
        uniquePositions.reserve(dst.indices.size());
        repVertex.reserve(dst.indices.size());
        for (size_t i = 0; i < dst.indices.size(); ++i)
        {
            const float* p = &dst.positions[dst.indices[i] * 3];
            std::uint64_t h = 1469598103934665603ull;
            for (int c = 0; c < 3; ++c)
            {
                std::uint32_t bits = 0;
                std::memcpy(&bits, &p[c], sizeof(bits));
                h ^= bits;
                h *= 1099511628211ull;
            }
            const auto inserted = uniquePositions.emplace(h, static_cast<std::uint32_t>(uniquePositions.size()));
            if (inserted.second) repVertex.push_back(dst.indices[i]);
            posIds[i] = inserted.first->second;
        }
        std::unordered_map<std::uint64_t, std::uint32_t> edgeCount;
        auto addEdge = [&edgeCount](std::uint32_t a, std::uint32_t b) {
            const std::uint64_t key = (static_cast<std::uint64_t>(std::min(a, b)) << 32) |
                                      static_cast<std::uint64_t>(std::max(a, b));
            ++edgeCount[key];
        };
        for (size_t t = 0; t + 2 < posIds.size(); t += 3)
        {
            addEdge(posIds[t + 0], posIds[t + 1]);
            addEdge(posIds[t + 1], posIds[t + 2]);
            addEdge(posIds[t + 2], posIds[t + 0]);
        }
        bool closed = !edgeCount.empty();
        for (const auto& e : edgeCount)
        {
            if (e.second != 2)
            {
                closed = false;
                break;
            }
        }
        if (closed)
        {
            double volume = 0.0;
            for (size_t t = 0; t + 2 < dst.indices.size(); t += 3)
            {
                const float* a = &dst.positions[dst.indices[t + 0] * 3];
                const float* b = &dst.positions[dst.indices[t + 1] * 3];
                const float* c = &dst.positions[dst.indices[t + 2] * 3];
                volume += (static_cast<double>(a[0]) *
                               (static_cast<double>(b[1]) * c[2] - static_cast<double>(b[2]) * c[1]) -
                           static_cast<double>(a[1]) *
                               (static_cast<double>(b[0]) * c[2] - static_cast<double>(b[2]) * c[0]) +
                           static_cast<double>(a[2]) *
                               (static_cast<double>(b[0]) * c[1] - static_cast<double>(b[1]) * c[0])) / 6.0;
            }
            const double size = std::max({static_cast<double>(dst.max[0] - dst.min[0]),
                                          static_cast<double>(dst.max[1] - dst.min[1]),
                                          static_cast<double>(dst.max[2] - dst.min[2])});
            if (volume < -1e-6 * size * size * size)
            {
                for (size_t t = 0; t + 2 < dst.indices.size(); t += 3)
                    std::swap(dst.indices[t + 1], dst.indices[t + 2]);
                for (float& v : dst.normals) v = -v;
                dst.flipped += dst.indices.size() / 3;
            }
        }

        // Feature edges (roadmap P0 "shaded with edges"): boundary edges
        // (count 1), non-manifold edges (count > 2) and creases whose two
        // face normals differ by more than 30 degrees. Interior edges of a
        // smooth surface are dropped, otherwise every triangulated quad would
        // show its diagonal. Winding flips above negate all normals at once,
        // so the relative angles this pass measures are invariant.
        struct EdgeRec
        {
            std::uint32_t a = 0;
            std::uint32_t b = 0;
            std::uint32_t count = 0;
            float nx = 0, ny = 0, nz = 0;
            bool crease = false;
        };
        constexpr float kCreaseCos = 0.8660254f; // cos(30 deg)
        std::vector<EdgeRec> edgeRecs;
        std::unordered_map<std::uint64_t, std::uint32_t> edgeLookup;
        const size_t triCount = dst.indices.size() / 3;
        edgeRecs.reserve(triCount * 3 / 2 + 16);
        edgeLookup.reserve(triCount * 3 / 2 + 16);
        auto featureEdge = [&](std::uint32_t pa, std::uint32_t pb,
                               float nx, float ny, float nz) {
            const std::uint64_t key = (static_cast<std::uint64_t>(std::min(pa, pb)) << 32) |
                                      static_cast<std::uint64_t>(std::max(pa, pb));
            const auto inserted = edgeLookup.emplace(key, static_cast<std::uint32_t>(edgeRecs.size()));
            if (inserted.second)
            {
                EdgeRec rec;
                rec.a = std::min(pa, pb);
                rec.b = std::max(pa, pb);
                rec.count = 1;
                rec.nx = nx;
                rec.ny = ny;
                rec.nz = nz;
                edgeRecs.push_back(rec);
            }
            else
            {
                EdgeRec& rec = edgeRecs[inserted.first->second];
                ++rec.count;
                if (rec.count == 2 && rec.nx * nx + rec.ny * ny + rec.nz * nz < kCreaseCos)
                    rec.crease = true;
            }
        };
        for (size_t t = 0; t < triCount; ++t)
        {
            const std::uint32_t va = dst.indices[t * 3 + 0];
            const std::uint32_t vb = dst.indices[t * 3 + 1];
            const std::uint32_t vc = dst.indices[t * 3 + 2];
            const float* pa = &dst.positions[va * 3];
            const float* pb = &dst.positions[vb * 3];
            const float* pc = &dst.positions[vc * 3];
            const float e1x = pb[0] - pa[0], e1y = pb[1] - pa[1], e1z = pb[2] - pa[2];
            const float e2x = pc[0] - pa[0], e2y = pc[1] - pa[1], e2z = pc[2] - pa[2];
            float nx = e1y * e2z - e1z * e2y;
            float ny = e1z * e2x - e1x * e2z;
            float nz = e1x * e2y - e1y * e2x;
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
            if (len > 0.0f)
            {
                nx /= len;
                ny /= len;
                nz /= len;
            }
            featureEdge(posIds[t * 3 + 0], posIds[t * 3 + 1], nx, ny, nz);
            featureEdge(posIds[t * 3 + 1], posIds[t * 3 + 2], nx, ny, nz);
            featureEdge(posIds[t * 3 + 2], posIds[t * 3 + 0], nx, ny, nz);
        }
        for (const EdgeRec& e : edgeRecs)
        {
            if (e.count != 1 && e.count <= 2 && !e.crease) continue;
            dst.edges.push_back(repVertex[e.a]);
            dst.edges.push_back(repVertex[e.b]);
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

// Grow a world-space AABB by one instance-transformed geometry bound. The
// chunk fold previously folded the translation only, which shrank the header
// AABB by every geometry's own size (BIM members up to ~45 m) and broke
// box-fit framing plus tile coverage on large models. Rotates the 8 corners
// of the local AABB by the instance quaternion and scales/translates them.
//
// Convention: m[col * 3 + row] = M(row, col) of the SAME rotation matrix the
// GLSL quatToMat3 helper builds (column-major mat3 arguments in
// instance.vert/cull.comp).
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
uint32_t packColor(float r, float g, float b, float a)
{
    auto to8 = [](float v) -> uint32_t {
        const float c = std::max(0.0f, std::min(1.0f, v));
        return static_cast<uint32_t>(std::lround(c * 255.0f));
    };
    return to8(r) | (to8(g) << 8) | (to8(b) << 16) | (to8(a) << 24);
}

// Per-instance color from the FIRST material of the node. Meshes with several
// materials get the first one - per-face material colors would need
// geometry-level material groups, out of scope this round (documented).
uint32_t materialColor(const ufbx_material* mat)
{
    if (!mat) return 0xffffffffu;
    float r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
    if (mat->pbr.base_color.has_value)
    {
        r = static_cast<float>(mat->pbr.base_color.value_vec4.x);
        g = static_cast<float>(mat->pbr.base_color.value_vec4.y);
        b = static_cast<float>(mat->pbr.base_color.value_vec4.z);
    }
    else if (mat->fbx.diffuse_color.has_value)
    {
        r = static_cast<float>(mat->fbx.diffuse_color.value_vec4.x);
        g = static_cast<float>(mat->fbx.diffuse_color.value_vec4.y);
        b = static_cast<float>(mat->fbx.diffuse_color.value_vec4.z);
    }
    // Alpha: PBR opacity when authored; the legacy FBX transparency factor
    // uses the inverse convention (1.0 = fully transparent).
    if (mat->pbr.opacity.has_value)
        a = static_cast<float>(mat->pbr.opacity.value_real);
    else if (mat->fbx.transparency_factor.has_value)
        a = 1.0f - static_cast<float>(mat->fbx.transparency_factor.value_real);
    return packColor(r, g, b, a);
}

// Index dedup (default on, `--no-index-dedup` reverts). The corner stream arrives fully
// expanded - every triangle owns three unique vertices - so each triangle
// shades three fresh vertices and the post-transform vertex cache never hits.
// Merging identical QUANTIZED corners (position + normal + uv) into one vertex
// leaves the rasterized result bit-identical: the merged vertices hold exactly
// the values the expanded ones did, so only the index buffer changes. Measured
// headroom on real BIM meshes: 44-67% fewer vertex-shader invocations.
void dedupIndices(fvm::GeometryBuild* out)
{
    const size_t vertexCount = out->positions.size() / 3;
    if (vertexCount == 0 || out->indices.empty()) return;
    // A short but non-empty uv array would desynchronise after the merge.
    if (!out->uvs.empty() && out->uvs.size() < vertexCount * 2) return;
    const bool hasUv = out->uvs.size() >= vertexCount * 2;

    struct Key
    {
        int16_t p[3];
        int8_t n[2];
        float uv[2];
    };
    static_assert(sizeof(Key) == 16, "vertex dedup key must stay 16 bytes");
    struct KeyHash
    {
        size_t operator()(const Key& k) const
        {
            const uint8_t* b = reinterpret_cast<const uint8_t*>(&k);
            uint64_t h = 1469598103934665603ull;
            for (size_t i = 0; i < sizeof(Key); ++i) { h ^= b[i]; h *= 1099511628211ull; }
            return static_cast<size_t>(h);
        }
    };
    struct KeyEq
    {
        bool operator()(const Key& a, const Key& b) const
        {
            return std::memcmp(&a, &b, sizeof(Key)) == 0;
        }
    };

    std::unordered_map<Key, uint32_t, KeyHash, KeyEq> map;
    map.reserve(vertexCount);
    std::vector<uint32_t> remap(vertexCount);
    std::vector<int16_t> positions;
    std::vector<int8_t> normals;
    std::vector<float> uvs;
    positions.reserve(vertexCount * 3);
    normals.reserve(vertexCount * 2);
    if (hasUv) uvs.reserve(vertexCount * 2);
    for (size_t v = 0; v < vertexCount; ++v)
    {
        Key key{};
        key.p[0] = out->positions[v * 3 + 0];
        key.p[1] = out->positions[v * 3 + 1];
        key.p[2] = out->positions[v * 3 + 2];
        key.n[0] = out->normals[v * 2 + 0];
        key.n[1] = out->normals[v * 2 + 1];
        if (hasUv)
        {
            key.uv[0] = out->uvs[v * 2 + 0];
            key.uv[1] = out->uvs[v * 2 + 1];
        }
        const auto inserted = map.emplace(key, static_cast<uint32_t>(positions.size() / 3));
        if (inserted.second)
        {
            positions.push_back(key.p[0]);
            positions.push_back(key.p[1]);
            positions.push_back(key.p[2]);
            normals.push_back(key.n[0]);
            normals.push_back(key.n[1]);
            if (hasUv) { uvs.push_back(key.uv[0]); uvs.push_back(key.uv[1]); }
        }
        remap[v] = inserted.first->second;
    }
    const size_t merged = positions.size() / 3;
    if (merged == vertexCount) return; // nothing shared, keep the original

    for (uint32_t& index : out->indices) index = remap[index];
    // Feature edges carry local vertex ids too; remap them with the same table.
    for (uint32_t& index : out->edges) index = remap[index];
    out->positions = std::move(positions);
    out->normals = std::move(normals);
    if (hasUv) out->uvs = std::move(uvs);
}

// Quantize one mesh into the compressed representation. Runs on the Taskflow
// pool, one task per mesh.
void quantizeMesh(const RawMesh& raw, fvm::GeometryBuild* out, bool dedupVerts)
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
    out->edges = raw.edges;
    out->triColors = raw.triColors;
    // Texture coordinates ride along unquantized (2 floats per vertex).
    out->uvs = raw.uvs;
    if (dedupVerts) dedupIndices(out);
}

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
