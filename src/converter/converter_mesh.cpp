#include "converter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <unordered_map>

#include "hash.h"
#include "ufbx_mesh_util.h"

// Spatial split: large meshes become N sub-meshes with tighter AABBs so tile
// culling/Hi-Z can reject parts independently (roadmap P1). Recursive 2x2x2
// (by triangle centroid) up to depth 3, so the maxTris bound actually holds
// for concentrated meshes instead of stopping after one level.
static std::vector<RawMesh> splitRawMeshDepth(RawMesh src, size_t maxTris, int depth)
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

// Split by connected components (manifold-first, roadmap P1): a single FBX
// mesh can contain many disjoint shells (a floor slab with openings, a pipe
// rack, a whole city block). One instance of that mesh gets one huge AABB, so
// tile/frustum culling can never reject the hidden shells. Splitting the mesh
// into connected components before the spatial split gives every piece its own
// tight AABB (one instance per piece, same transform).
//
// Adjacency is by identical positions, matching finalizeMesh (the corner
// stream is unindexed). Components below minTris are merged into one remainder
// piece so a mesh made of thousands of slivers cannot explode the geometry
// count; maxPieces caps the large components (0 = unlimited).
std::vector<RawMesh> splitByComponents(RawMesh src, size_t minTris, size_t maxPieces)
{
    const size_t triCount = src.indices.size() / 3;
    if (triCount < 2) return {std::move(src)};

    std::unordered_map<std::uint64_t, std::uint32_t> uniquePositions;
    std::vector<std::uint32_t> posIds(src.indices.size());
    uniquePositions.reserve(src.indices.size());
    for (size_t i = 0; i < src.indices.size(); ++i)
    {
        const float* p = &src.positions[src.indices[i] * 3];
        std::uint64_t h = 1469598103934665603ull;
        for (int c = 0; c < 3; ++c)
        {
            std::uint32_t bits = 0;
            std::memcpy(&bits, &p[c], sizeof(bits));
            h ^= bits;
            h *= 1099511628211ull;
        }
        const auto inserted = uniquePositions.emplace(
            h, static_cast<std::uint32_t>(uniquePositions.size()));
        posIds[i] = inserted.first->second;
    }

    // Union-find over triangles: two triangles that share an edge belong to
    // the same connected surface.
    std::vector<std::uint32_t> parent(triCount);
    for (size_t t = 0; t < triCount; ++t) parent[t] = static_cast<std::uint32_t>(t);
    auto find = [&](std::uint32_t x) {
        while (parent[x] != x)
        {
            parent[x] = parent[parent[x]];
            x = parent[x];
        }
        return x;
    };
    auto unite = [&](std::uint32_t a, std::uint32_t b) {
        a = find(a);
        b = find(b);
        if (a != b) parent[b] = a;
    };
    std::unordered_map<std::uint64_t, std::uint32_t> edgeOwner;
    edgeOwner.reserve(triCount * 2 + 16);
    for (size_t t = 0; t < triCount; ++t)
    {
        for (int e = 0; e < 3; ++e)
        {
            std::uint32_t a = posIds[t * 3 + e];
            std::uint32_t b = posIds[t * 3 + (e + 1) % 3];
            if (a > b) std::swap(a, b);
            const std::uint64_t key = (static_cast<std::uint64_t>(a) << 32) |
                                      static_cast<std::uint64_t>(b);
            const auto inserted = edgeOwner.emplace(key, static_cast<std::uint32_t>(t));
            if (!inserted.second) unite(static_cast<std::uint32_t>(t), inserted.first->second);
        }
    }

    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> groups;
    groups.reserve(triCount);
    for (size_t t = 0; t < triCount; ++t)
        groups[find(static_cast<std::uint32_t>(t))].push_back(static_cast<std::uint32_t>(t));
    if (groups.size() <= 1) return {std::move(src)};

    std::vector<std::vector<std::uint32_t>> comps;
    comps.reserve(groups.size());
    for (auto& kv : groups) comps.push_back(std::move(kv.second));
    // Deterministic order: largest first, ties by first triangle.
    std::sort(comps.begin(), comps.end(), [](const auto& a, const auto& b) {
        if (a.size() != b.size()) return a.size() > b.size();
        return a.front() < b.front();
    });

    std::vector<std::vector<std::uint32_t>> pieces;
    std::vector<std::uint32_t> remainder;
    size_t largeCount = 0;
    for (const auto& c : comps)
        if (c.size() >= minTris) ++largeCount;
    size_t keepLarge = maxPieces == 0 ? largeCount : std::min(maxPieces, largeCount);
    // Leave one slot for the remainder when small/overflow components exist,
    // so the cap is the real piece count, not cap+1.
    if (maxPieces > 0 && keepLarge == maxPieces &&
        (largeCount > keepLarge || largeCount < comps.size()))
        keepLarge = maxPieces - 1;
    for (size_t c = 0; c < comps.size(); ++c)
    {
        const bool large = comps[c].size() >= minTris;
        if (large && pieces.size() < keepLarge) pieces.push_back(std::move(comps[c]));
        else remainder.insert(remainder.end(), comps[c].begin(), comps[c].end());
    }
    if (!remainder.empty()) pieces.push_back(std::move(remainder));
    if (pieces.size() <= 1) return {std::move(src)};

    auto buildPiece = [&](const std::vector<std::uint32_t>& tris, size_t pieceIndex,
                          bool isRemainder) {
        RawMesh out;
        out.name = src.name + (isRemainder ? "_rest" : "_c" + std::to_string(pieceIndex));
        out.materialIndex = src.materialIndex;
        out.degenerate = 0;
        out.flipped = 0;
        out.min[0] = out.min[1] = out.min[2] = 1e30f;
        out.max[0] = out.max[1] = out.max[2] = -1e30f;
        out.indices.reserve(tris.size() * 3);
        for (uint32_t t : tris)
        {
            const std::uint32_t base = static_cast<std::uint32_t>(out.positions.size() / 3);
            for (int k = 0; k < 3; ++k)
            {
                const std::uint32_t idx = src.indices[t * 3 + k];
                for (int c = 0; c < 3; ++c)
                {
                    const float v = src.positions[idx * 3 + c];
                    out.positions.push_back(v);
                    out.normals.push_back(src.normals[idx * 3 + c]);
                    out.min[c] = std::min(out.min[c], v);
                    out.max[c] = std::max(out.max[c], v);
                }
                if (idx * 2 + 1 < src.uvs.size())
                {
                    out.uvs.push_back(src.uvs[idx * 2 + 0]);
                    out.uvs.push_back(src.uvs[idx * 2 + 1]);
                }
                else
                {
                    out.uvs.push_back(0.0f);
                    out.uvs.push_back(0.0f);
                }
                out.indices.push_back(base + static_cast<std::uint32_t>(k));
            }
            if (t < src.triColors.size()) out.triColors.push_back(src.triColors[t]);
            if (t < src.triMaterial.size()) out.triMaterial.push_back(src.triMaterial[t]);
        }
        // The source mesh was already oriented as a whole; re-running the
        // closed-volume flip per component would invert cavity shells (a
        // hollow solid's inner shell has negative volume on its own). Only
        // rebuild the feature edges.
        finalizeMesh(out, /*fixOrientation=*/false);
        return out;
    };

    std::vector<RawMesh> out;
    out.reserve(pieces.size());
    for (size_t p = 0; p < pieces.size(); ++p)
        out.push_back(buildPiece(pieces[p], p, p + 1 == pieces.size()));
    return out;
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


void extractMesh(size_t meshIndex, const ufbx_mesh* src, RawMesh* dst)
{
    if (!src || src->num_indices == 0 || src->num_vertices == 0) return;

    // UV set selection: ufbx exposes every LayerElementUV as mesh.uv_sets and
    // the texture names the one it samples (ufbx_texture.uv_set). Use the set
    // of the first textured material; set 0 when nothing names one. Before
    // this the converter always read set 0, so a model whose base-color map
    // lives on UV1 rendered with the wrong coordinates.
    size_t uvSetIndex = 0;
    for (size_t mi = 0; mi < src->materials.count; ++mi)
    {
        const ufbx_material* mat = src->materials.data[mi];
        if (!mat) continue;
        const ufbx_texture* tex = mat->pbr.base_color.texture;
        if (!tex) tex = mat->fbx.diffuse_color.texture;
        if (!tex || tex->uv_set.length == 0) continue;
        for (size_t s = 0; s < src->uv_sets.count; ++s)
        {
            const ufbx_string& name = src->uv_sets.data[s].name;
            if (name.length == tex->uv_set.length &&
                std::memcmp(name.data, tex->uv_set.data, name.length) == 0)
            {
                uvSetIndex = s;
                break;
            }
        }
        break;
    }
    dst->name = std::string(src->name.data, src->name.length);
    if (dst->name.empty()) dst->name = "geometry_" + std::to_string(meshIndex);
    if (uvSetIndex != 0)
        std::printf("[fbx2fvm] uv set: mesh '%s' uses UV set %zu\n",
                    dst->name.c_str(), uvSetIndex);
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
        // Shared helper: ufbx_triangulate_face returns the number of
        // TRIANGLES; each triangle is 3 indices into corner space. Triangle
        // -> 1, quad -> 2, ngon -> n - 2, with the fan fallback kept in the
        // same corner space (see core/ufbx_mesh_util.h).
        const uint32_t emitted = fvm::triangulateFace(src, face, triangles);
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
            const ufbx_vertex_vec2& uvAttr =
                (uvSetIndex < src->uv_sets.count)
                    ? src->uv_sets.data[uvSetIndex].vertex_uv
                    : src->vertex_uv;
            const bool hasUv = uvAttr.exists;
            for (int k = 0; k < 3; ++k)
            {
                const uint32_t corner = triangles[t + k];
                const ufbx_vec3 pos = fvm::meshPosition(src, corner);
                const ufbx_vec3 nor = fvm::meshNormal(src, corner);
                p[k][0] = static_cast<float>(pos.x);
                p[k][1] = static_cast<float>(pos.y);
                p[k][2] = static_cast<float>(pos.z);
                n[k][0] = static_cast<float>(nor.x);
                n[k][1] = static_cast<float>(nor.y);
                n[k][2] = static_cast<float>(nor.z);
                // UVs are per corner (same index space as positions).
                const ufbx_vec2 tuv =
                    (hasUv && uvAttr.indices.count > corner)
                        ? uvAttr.values[uvAttr.indices[corner]]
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

void finalizeMesh(RawMesh& dst, bool fixOrientation)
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
        dst.closed = closed;
        if (closed && fixOrientation)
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

static uint32_t packColor(float r, float g, float b, float a)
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
    // Fallback is opaque white (the converter has always used it when a mesh
    // carries no material); alpha comes from PBR opacity or the inverted
    // legacy transparency factor.
    const fvm::MaterialSample s = fvm::sampleMaterial(mat, fvm::MaterialSample{});
    return packColor(s.r, s.g, s.b, s.a);
}

// Index dedup (default on, `--no-index-dedup` reverts). The corner stream arrives fully
// expanded - every triangle owns three unique vertices - so each triangle
// shades three fresh vertices and the post-transform vertex cache never hits.
// Merging identical QUANTIZED corners (position + normal + uv) into one vertex
// leaves the rasterized result bit-identical: the merged vertices hold exactly
// the values the expanded ones did, so only the index buffer changes. Measured
// headroom on real BIM meshes: 44-67% fewer vertex-shader invocations.
static void dedupIndices(fvm::GeometryBuild* out)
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
            return static_cast<size_t>(fvm::fnv1a(&k, sizeof(Key)));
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
    out->closed = raw.closed;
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

