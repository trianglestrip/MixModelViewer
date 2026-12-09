#include "gpu_resources.h"

#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gpu {

void UploadedBuffers::destroy(osg::GLExtensions* g)
{
    if (vao) g->glDeleteVertexArrays(1, &vao);
    if (cubeVao) g->glDeleteVertexArrays(1, &cubeVao);
    if (edgeVao) g->glDeleteVertexArrays(1, &edgeVao);
    if (gatherVao) g->glDeleteVertexArrays(1, &gatherVao);
    if (gatherEdgeVao) g->glDeleteVertexArrays(1, &gatherEdgeVao);
    for (TexturePool& pool : texturePools)
    {
        if (pool.array) ::glDeleteTextures(1, &pool.array);
        pool.array = 0;
    }
    const unsigned int buffers[] = {positionVbo, normalVbo, ebo, edgeEbo, instanceSsbo, compactSsbo,
                                    colorSsbo, triColorRangeSsbo, triColorSsbo, materialSsbo, uvVbo,
                                    gatherSsbo, slotToGeomSsbo,
                                    texturePools[0].pageSsbo, texturePools[1].pageSsbo,
                                    selectionSsbo,
                                    pickCountSsbo, pickCommandSsbo,
                                    geometrySsbo, geomOffsetSsbo,
                                    tileSsbo, tileVisibleSsbo, tileActivationSsbo,
                                    proxySsbo, lodCountSsbo,
                                    cubePositionVbo, cubeNormalVbo, cubeEbo,
                                    proxyListSsbo, pageTableSsbo};
    for (unsigned int b : buffers)
    {
        if (b) g->glDeleteBuffers(1, &b);
    }
    for (unsigned int& b : countSsbo)
    {
        if (b) g->glDeleteBuffers(1, &b);
        b = 0;
    }
    for (unsigned int& b : commandSsbo)
    {
        if (b) g->glDeleteBuffers(1, &b);
        b = 0;
    }
    vao = positionVbo = normalVbo = ebo = instanceSsbo = compactSsbo = 0;
    gatherVao = gatherEdgeVao = gatherSsbo = slotToGeomSsbo = 0;
    edgeEbo = edgeVao = 0;
    hasEdges = false;
    selectionSsbo = 0;
    colorSsbo = 0;
    triColorRangeSsbo = triColorSsbo = 0;
    hasTriColors = false;
    materialSsbo = 0;
    materialCount = 0;
    uvVbo = 0;
    for (TexturePool& pool : texturePools)
        pool = TexturePool{};
    textureCount = 0;
    textureMaxW = textureMaxH = 0;
    textureTick = 0;
    textureBytes = 0;
    hasColors = false;
    transparentGeometries.clear();
    opaqueRuns.clear();
    geometryCenters.clear();
    pickCountSsbo = pickCommandSsbo = geometrySsbo = geomOffsetSsbo = 0;
    tileSsbo = tileVisibleSsbo = tileActivationSsbo = proxySsbo = lodCountSsbo = 0;
    cubeVao = cubePositionVbo = cubeNormalVbo = cubeEbo = 0;
    proxyListSsbo = 0;
    pageTableSsbo = 0;
    chunkSize = 0;
    chunkCount = 0;
    residentSlots = 0;
    tileCount = 0;
}

namespace {

unsigned int makeBuffer(osg::GLExtensions* g, GLenum target,
                        size_t bytes, const void* data, GLenum usage)
{
    unsigned int id = 0;
    g->glGenBuffers(1, &id);
    g->glBindBuffer(target, id);
    g->glBufferData(target, static_cast<GLsizeiptr>(bytes), data, usage);
    g->glBindBuffer(target, 0);
    return id;
}

} // namespace

namespace {

// Transparency classification for the two-pass draw (see UploadedBuffers).
// A geometry joins the transparent pass when ANY alpha source authored for
// it is below fully opaque: material baseColor.a, a per-face triColor alpha,
// or an instance color alpha on an instance that references it. Instances of
// a transparent-classified geometry that are individually opaque still draw
// in the second pass (blend is the identity at alpha 1) - the per-instance
// sort refinement is a documented limitation. Idempotent: recomputes from
// the mapped model, so the deferred-geometry re-upload path can repeat it.
void classifyTransparency(const fvm::Model& model, UploadedBuffers* out)
{
    out->transparentGeometries.clear();
    out->opaqueRuns.clear();
    const size_t geomCount = model.geometryCount();
    out->geometryCenters.assign(geomCount, {0.0f, 0.0f, 0.0f});
    if (geomCount == 0) return;

    std::vector<char> transparent(geomCount, 0);
    std::vector<std::array<double, 3>> centerSum(geomCount, {0.0, 0.0, 0.0});
    std::vector<uint32_t> centerCount(geomCount, 0);

    const fvm::Instance* instances = model.instanceData();
    const uint32_t* colors = model.hasColors() ? model.colorData() : nullptr;
    // Local AABB centers per geometry, for world-space sort centers below.
    std::vector<std::array<float, 3>> localCenters(geomCount);
    for (size_t g = 0; g < geomCount; ++g)
    {
        const fvm::GeometryView geom = model.geometry(g);
        localCenters[g] = {geom.min[0] + geom.extent[0] * 0.5f,
                           geom.min[1] + geom.extent[1] * 0.5f,
                           geom.min[2] + geom.extent[2] * 0.5f};
    }
    if (instances)
    {
        for (size_t i = 0; i < model.instanceCount(); ++i)
        {
            const uint32_t gid = instances[i].geometryId;
            if (gid >= geomCount) continue;
            // World center = R * (localCenter * scale) + t (the cull shader's
            // transform). Averaging raw translations instead put the sort
            // center at the instance origin, which is wrong for geometries
            // whose local frame sits far from the origin (IFC assets).
            const float* q = instances[i].q; // x,y,z,w
            const float x = q[0], y = q[1], z = q[2], w = q[3];
            const float s = instances[i].scale;
            const float px = localCenters[gid][0] * s;
            const float py = localCenters[gid][1] * s;
            const float pz = localCenters[gid][2] * s;
            const float r00 = 1.0f - 2.0f * (y * y + z * z);
            const float r01 = 2.0f * (x * y - z * w);
            const float r02 = 2.0f * (x * z + y * w);
            const float r10 = 2.0f * (x * y + z * w);
            const float r11 = 1.0f - 2.0f * (x * x + z * z);
            const float r12 = 2.0f * (y * z - x * w);
            const float r20 = 2.0f * (x * z - y * w);
            const float r21 = 2.0f * (y * z + x * w);
            const float r22 = 1.0f - 2.0f * (x * x + y * y);
            centerSum[gid][0] += r00 * px + r01 * py + r02 * pz + instances[i].t[0];
            centerSum[gid][1] += r10 * px + r11 * py + r12 * pz + instances[i].t[1];
            centerSum[gid][2] += r20 * px + r21 * py + r22 * pz + instances[i].t[2];
            ++centerCount[gid];
            if (colors && ((colors[i] >> 24) & 0xffu) < 255u)
                transparent[gid] = 1;
        }
    }

    if (model.materialCount() > 0)
    {
        // Per-material transparency: baseColor alpha, plus texture alpha
        // (sampled and multiplied in the fragment stage). Material 0 is the
        // default and never consulted by the vertex stage (materialId > 0
        // gate), so it must not classify either. BC7 alpha cannot be scanned
        // cheaply - treat BC7-textured materials as potentially transparent;
        // BC1 carries no usable alpha. RGBA8 is scanned for a translucent
        // texel.
        const fvm::MaterialRecord* mats = model.materialData();
        std::vector<char> matTransparent(model.materialCount(), 0);
        for (size_t m = 1; m < model.materialCount(); ++m)
        {
            if (mats[m].baseColor[3] < 0.999f) { matTransparent[m] = 1; continue; }
            const uint32_t texId = mats[m].textureId;
            if (texId == 0 || texId >= model.textureCount() || !model.hasTextures())
                continue;
            const fvm::TextureRecord& tex = model.textureData()[texId];
            if (tex.format == 3) { matTransparent[m] = 1; continue; }
            if (tex.format != 0) continue;
            const uint8_t* pixels = model.texturePixels();
            if (!pixels || static_cast<size_t>(tex.dataOffset) + tex.dataBytes > model.texturePixelBytes())
                continue;
            const size_t texels = static_cast<size_t>(tex.width) * tex.height;
            for (size_t k = 0; k < texels; ++k)
            {
                if (pixels[tex.dataOffset + k * 4 + 3] < 255u)
                {
                    matTransparent[m] = 1;
                    break;
                }
            }
        }
        for (size_t g = 0; g < geomCount; ++g)
        {
            const uint32_t mid = model.geometry(g).materialId;
            if (mid > 0 && mid < model.materialCount() && matTransparent[mid])
                transparent[g] = 1;
        }
    }

    if (model.hasTriColors())
    {
        const fvm::EdgeRange* ranges = model.triColorRanges();
        const uint32_t* triColors = model.triColors();
        for (size_t g = 0; g < geomCount; ++g)
        {
            if (transparent[g]) continue;
            for (uint32_t k = 0; k < ranges[g].count; ++k)
            {
                if (((triColors[ranges[g].first + k] >> 24) & 0xffu) < 255u)
                {
                    transparent[g] = 1;
                    break;
                }
            }
        }
    }

    for (size_t g = 0; g < geomCount; ++g)
    {
        const fvm::GeometryView geom = model.geometry(g);
        if (centerCount[g] > 0)
        {
            const double n = static_cast<double>(centerCount[g]);
            out->geometryCenters[g] = {static_cast<float>(centerSum[g][0] / n),
                                       static_cast<float>(centerSum[g][1] / n),
                                       static_cast<float>(centerSum[g][2] / n)};
        }
        else
        {
            out->geometryCenters[g] = {geom.min[0] + geom.extent[0] * 0.5f,
                                       geom.min[1] + geom.extent[1] * 0.5f,
                                       geom.min[2] + geom.extent[2] * 0.5f};
        }
        if (transparent[g])
            out->transparentGeometries.push_back(static_cast<uint32_t>(g));
    }

    uint32_t runBegin = 0;
    for (uint32_t g = 0; g < geomCount; ++g)
    {
        if (transparent[g])
        {
            if (g > runBegin) out->opaqueRuns.push_back({runBegin, g});
            runBegin = g + 1;
        }
    }
    if (runBegin < geomCount)
        out->opaqueRuns.push_back({runBegin, static_cast<uint32_t>(geomCount)});
}

} // namespace

bool uploadGeometryBuffers(osg::GLExtensions* g, const fvm::Model& model, UploadedBuffers* out)
{
    // Deferred-geometry re-upload after eviction: refresh the transparency
    // classification alongside the GL objects (idempotent, CPU-only).
    classifyTransparency(model, out);
    if (!out->positionVbo) out->positionVbo = makeBuffer(g, GL_ARRAY_BUFFER, model.positionBytes(), model.positionsBase(), GL_STATIC_DRAW);
    if (!out->normalVbo) out->normalVbo = makeBuffer(g, GL_ARRAY_BUFFER, model.normalBytes(), model.normalsBase(), GL_STATIC_DRAW);
    if (!out->ebo) out->ebo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER, model.indexBytes(), model.indicesBase(), GL_STATIC_DRAW);
    if (!out->vao) g->glGenVertexArrays(1, &out->vao);
    g->glBindVertexArray(out->vao);
    g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
    g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);
    if (out->hasEdges && model.edgeBytes() > 0 && model.edgesBase()) {
        if (!out->edgeEbo) out->edgeEbo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER, model.edgeBytes(), model.edgesBase(), GL_STATIC_DRAW);
        if (!out->edgeVao) g->glGenVertexArrays(1, &out->edgeVao);
        g->glBindVertexArray(out->edgeVao);
        g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->edgeEbo);
        g->glBindVertexArray(0);
    }
    rebuildGatherBuffers(g, out);
    return out->positionVbo != 0 && out->normalVbo != 0 && out->ebo != 0 && out->vao != 0;
}

void destroyGeometryBuffers(osg::GLExtensions* g, UploadedBuffers* out)
{
    if (!g || !out) return;
    if (out->vao) { g->glDeleteVertexArrays(1, &out->vao); out->vao = 0; }
    if (out->edgeVao) { g->glDeleteVertexArrays(1, &out->edgeVao); out->edgeVao = 0; }
    if (out->gatherVao) { g->glDeleteVertexArrays(1, &out->gatherVao); out->gatherVao = 0; }
    if (out->gatherEdgeVao) { g->glDeleteVertexArrays(1, &out->gatherEdgeVao); out->gatherEdgeVao = 0; }
    const unsigned int bufs[] = {out->positionVbo, out->normalVbo, out->ebo, out->edgeEbo,
                                 out->gatherSsbo, out->slotToGeomSsbo};
    for (unsigned int b : bufs) { if (b) g->glDeleteBuffers(1, &b); }
    out->positionVbo = out->normalVbo = out->ebo = out->edgeEbo = 0;
    out->gatherSsbo = out->slotToGeomSsbo = 0;
}

bool rebuildGatherBuffers(osg::GLExtensions* g, UploadedBuffers* out)
{
    if (!g || !out || !out->ebo || !out->positionVbo || !out->normalVbo)
        return false;
    if (out->gatherVao && out->gatherSsbo)
        return true; // built by upload() and never destroyed

    // Slot capacity + slot->geometry map recomputed from the uploaded
    // per-geometry capacities (the CPU-side arrays upload() used are gone).
    size_t running = 0;
    for (const uint32_t cap : out->geometryCapacity) running += cap;
    if (running == 0) return false;
    if (!out->slotToGeomSsbo)
    {
        std::vector<uint32_t> slotToGeom(running, 0);
        size_t base = 0;
        for (size_t geom = 0; geom < out->geometryCapacity.size(); ++geom)
        {
            for (uint32_t i = 0; i < out->geometryCapacity[geom]; ++i)
                slotToGeom[base + i] = static_cast<uint32_t>(geom);
            base += out->geometryCapacity[geom];
        }
        out->slotToGeomSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                         slotToGeom.size() * sizeof(uint32_t),
                                         slotToGeom.data(), GL_STATIC_DRAW);
    }
    if (!out->gatherSsbo)
    {
        out->gatherSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     running * kGatherStride, nullptr, GL_DYNAMIC_DRAW);
    }
    if (!out->gatherSsbo) return false;

    const auto setupGatherVao = [&](unsigned int elementBuffer, unsigned int* vaoOut) {
        if (!elementBuffer) return;
        if (*vaoOut) { g->glDeleteVertexArrays(1, vaoOut); *vaoOut = 0; }
        g->glGenVertexArrays(1, vaoOut);
        g->glBindVertexArray(*vaoOut);
        g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        if (out->uvVbo)
        {
            g->glBindBuffer(GL_ARRAY_BUFFER, out->uvVbo);
            g->glEnableVertexAttribArray(9);
            g->glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, 8, reinterpret_cast<void*>(0));
        }
        g->glBindBuffer(GL_ARRAY_BUFFER, out->gatherSsbo);
        const GLsizei stride = static_cast<GLsizei>(kGatherStride);
        g->glEnableVertexAttribArray(2);
        g->glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
        g->glEnableVertexAttribArray(3);
        g->glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(16));
        g->glEnableVertexAttribArray(4);
        g->glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(28));
        g->glEnableVertexAttribArray(5);
        g->glVertexAttribIPointer(5, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(32));
        g->glEnableVertexAttribArray(6);
        g->glVertexAttribIPointer(6, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(36));
        g->glEnableVertexAttribArray(7);
        g->glVertexAttribIPointer(7, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(40));
        g->glEnableVertexAttribArray(8);
        g->glVertexAttribIPointer(8, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(44));
        for (unsigned int loc = 2; loc <= 8; ++loc)
            g->glVertexAttribDivisor(loc, 1);
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elementBuffer);
        g->glBindVertexArray(0);
    };
    setupGatherVao(out->ebo, &out->gatherVao);
    if (out->edgeEbo) setupGatherVao(out->edgeEbo, &out->gatherEdgeVao);
    return out->gatherVao != 0;
}

bool uploadTextureLayer(osg::GLExtensions* g, const fvm::Model& model,
                        unsigned int textureArray, uint32_t entry, uint32_t layer,
                        uint32_t arrayFormat)
{
    if (!g || textureArray == 0 || entry >= model.textureCount()) return false;
    const fvm::TextureRecord& tex = model.textureData()[entry];
    if (tex.width == 0 || tex.height == 0) return false;
    if (static_cast<size_t>(tex.dataOffset) + tex.dataBytes > model.texturePixelBytes())
        return false;
    const uint8_t* pixels = model.texturePixels() + tex.dataOffset;

    if (tex.format == 2 || tex.format == 3)
    {
        // Pre-compressed sRGB blocks: upload verbatim, but only into an array
        // whose storage format matches (GL forbids mixing).
        if (tex.format != arrayFormat) return false;
        const uint32_t internal = (tex.format == 2)
            ? 0x8C4D /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT */
            : 0x8E8D /* GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM */;
        ::glBindTexture(GL_TEXTURE_2D_ARRAY, textureArray);
        g->glCompressedTexSubImage3D(
            GL_TEXTURE_2D_ARRAY, 0, 0, 0, static_cast<GLint>(layer),
            static_cast<GLsizei>(tex.width), static_cast<GLsizei>(tex.height), 1,
            internal, static_cast<GLsizei>(tex.dataBytes), pixels);
        return true;
    }

    std::vector<uint8_t> inflated;
    if (tex.format == 1)
    {
        // zlib-compressed RGBA8: inflate to w*h*4 before upload.
        const size_t raw = static_cast<size_t>(tex.width) * tex.height * 4;
        inflated.resize(raw);
        uLongf dstLen = static_cast<uLongf>(raw);
        const int rc = ::uncompress(inflated.data(), &dstLen, pixels,
                                   static_cast<uLong>(tex.dataBytes));
        if (rc != Z_OK || dstLen != raw) return false;
        pixels = inflated.data();
    }
    else if (tex.format != 0)
    {
        return false; // unknown format
    }
    if (arrayFormat != 0) return false; // mixed formats cannot share an array
    ::glBindTexture(GL_TEXTURE_2D_ARRAY, textureArray);
    g->glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, static_cast<GLint>(layer),
                       static_cast<GLsizei>(tex.width), static_cast<GLsizei>(tex.height), 1,
                       GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    return true;
}

bool upload(osg::GLExtensions* g, const fvm::Model& model,
            UploadedBuffers* out, std::string* error,
            bool deferGeometry)
{
    out->geometryCount = model.geometryCount();
    out->instanceCount = model.instanceCount();

    // The mapped model keeps every bulk array in the page cache. We build
    // only the small metadata (geometry records, offsets, commands) on the
    // heap; the vertex, index and instance data is uploaded by pointer.
    std::vector<GeometryRecord> geomRecords;
    geomRecords.reserve(model.geometryCount());
    std::vector<uint32_t> geomOffsets(model.geometryCount(), 0);
    std::vector<DrawElementsIndirectCommand> commands;
    // [0..G) triangles, [G..2G) edges, [2G] proxy, [2G+1..3G+1) rescue
    // triangles. Always the full layout so the command offsets never depend
    // on whether the file carries edges.
    commands.reserve(model.geometryCount() * 3 + 2);
    std::vector<DrawElementsIndirectCommand> edgeCommands;
    edgeCommands.reserve(model.geometryCount());
    uint32_t totalEdgeIndices = 0;

    // Per-geometry instance capacity drives the compact buffer layout.
    // The same scan collects the instance tileId space: legacy files (no
    // tile table) still bucket instances by tileId, and the cull shader's
    // legacy path gates on tileActivation[inst.tileId] - see the
    // activation buffer sizing below.
    std::vector<uint32_t> capacity(model.geometryCount(), 0);
    uint32_t maxTileId = 0;
    const fvm::Instance* instances = model.instanceData();
    if (instances)
    {
        for (size_t i = 0; i < model.instanceCount(); ++i)
        {
            const uint32_t gid = instances[i].geometryId;
            if (gid < capacity.size()) ++capacity[gid];
            maxTileId = std::max(maxTileId, instances[i].tileId);
        }
    }
    out->geometryCapacity = capacity;
    classifyTransparency(model, out);

    uint32_t running = 0;
    for (size_t g = 0; g < model.geometryCount(); ++g)
    {
        const fvm::GeometryView geom = model.geometry(g);
        GeometryRecord record{};
        record.firstIndex = static_cast<uint32_t>(geom.indices - model.indicesBase());
        record.count = static_cast<uint32_t>(geom.indexCount);
        record.baseVertex = static_cast<uint32_t>(geom.positions - model.positionsBase()) / 3;
        // The record's padding field carries the material id (0 = default).
        record.padding = geom.materialId;
        for (int c = 0; c < 3; ++c)
        {
            record.min[c] = geom.min[c];
            record.extent[c] = geom.extent[c];
        }
        geomRecords.push_back(record);

        DrawElementsIndirectCommand cmd{};
        cmd.count = static_cast<uint32_t>(geom.indexCount);
        cmd.instanceCount = 0;
        cmd.firstIndex = record.firstIndex;
        cmd.baseVertex = record.baseVertex;
        // baseInstance is the compact-list/gather offset of this geometry.
        // The attribute path uses it to fetch the per-instance gather record
        // (baseInstance + gl_InstanceID); the gather record itself carries
        // the geometry id. The pick command buffer below keeps the old
        // geometry-id value for its compact-list path.
        cmd.baseInstance = running;
        commands.push_back(cmd);
        // Edge command (same geometry order): indexCount = 2 per feature
        // edge, firstIndex = offset into the edge index blob, baseVertex
        // lifts the stored local vertex pair into the global vertex array.
        // Edge-less geometries keep count 0; the draw is a no-op.
        DrawElementsIndirectCommand edgeCmd{};
        edgeCmd.count = static_cast<uint32_t>(geom.edgeCount * 2);
        edgeCmd.instanceCount = 0;
        edgeCmd.firstIndex = geom.edges
            ? static_cast<uint32_t>(geom.edges - model.edgesBase())
            : 0;
        edgeCmd.baseVertex = record.baseVertex;
        edgeCmd.baseInstance = running;
        edgeCommands.push_back(edgeCmd);
        totalEdgeIndices += static_cast<uint32_t>(geom.edgeCount * 2);

        geomOffsets[g] = running;
        running += capacity[g];
    }

    // Compact-list slot -> geometry id. The gather pass uses it to reject
    // slots past each geometry's visible count and to write the gather record
    // at the same offset the draw's instance attributes read.
    std::vector<uint32_t> slotToGeom(running, 0);
    for (size_t g = 0; g < model.geometryCount(); ++g)
        for (uint32_t i = 0; i < capacity[g]; ++i)
            slotToGeom[geomOffsets[g] + i] = static_cast<uint32_t>(g);

    // Trailing proxy command at index 2*geometryCount (interaction LOD
    // degrade): count = 36 cube indices, instanceCount is mutated by the
    // cull shader (atomicMax against the shared proxy list) and cleared by
    // the reset pass like every per-geometry command. The draw pass
    // selects it through the MDI byte offset, so the main drawcount stays
    // geometryCount and legacy paths never see it.
    commands.insert(commands.end(), edgeCommands.begin(), edgeCommands.end());
    DrawElementsIndirectCommand proxyCmd{};
    proxyCmd.count = 36;
    proxyCmd.instanceCount = 0;
    proxyCmd.firstIndex = 0;
    proxyCmd.baseVertex = 0;
    // baseInstance = 0: the proxy vertex path resolves the geometry through
    // the instance record, so gl_BaseInstance carries no meaning there.
    proxyCmd.baseInstance = 0;
    commands.push_back(proxyCmd);

    // Rescue triangle segment (GPU two-pass occlusion rescue, opt-in): same
    // immutable fields as the pass-1 triangles, instanceCount starts at 0 and
    // is cleared by the reset pass like every other command, so the segment
    // costs only memory while the rescue is disabled.
    for (size_t gi = 0; gi < model.geometryCount(); ++gi)
    {
        DrawElementsIndirectCommand rescue = commands[gi];
        rescue.instanceCount = 0;
        commands.push_back(rescue);
    }

    const void* posData = deferGeometry ? nullptr : static_cast<const void*>(model.positionsBase());
    const void* normData = deferGeometry ? nullptr : static_cast<const void*>(model.normalsBase());
    const void* idxData = deferGeometry ? nullptr : static_cast<const void*>(model.indicesBase());
    const GLenum geomUsage = deferGeometry ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW;
    out->positionVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                  model.positionBytes(), posData, geomUsage);
    out->normalVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                 model.normalBytes(), normData, geomUsage);
    out->ebo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER,
                           model.indexBytes(), idxData, geomUsage);
    // Optional per-vertex UVs (location 9, 2 floats per vertex). Only files
    // written by the UV-aware converter carry them.
    if (model.hasUvs() && model.uvData() && model.uvFloatCount() > 0)
        out->uvVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                model.uvFloatCount() * sizeof(float),
                                model.uvData(), GL_STATIC_DRAW);

    // OpenGL 4.6 core profile requires a bound VAO for vertex attribute setup.
    g->glGenVertexArrays(1, &out->vao);
    g->glBindVertexArray(out->vao);

    // Positions: 3 x int16, stride 6 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
    // Normals: 2 x int8 (oct encoded), stride 2 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
    if (out->uvVbo)
    {
        g->glBindBuffer(GL_ARRAY_BUFFER, out->uvVbo);
        g->glEnableVertexAttribArray(9);
        g->glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, 8, reinterpret_cast<void*>(0));
    }

    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);

    // --- Feature edges ------------------------------------------------------
    // Same vertex attributes, different element buffer. The edge blob holds
    // local vertex pairs per geometry; baseVertex in each edge command lifts
    // them into the shared vertex array, so the mapped bytes upload as-is.
    out->hasEdges = model.hasEdges() && totalEdgeIndices > 0;    if (out->hasEdges)
    {
        out->edgeEbo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER,
                                  model.edgeBytes(), model.edgesBase(),
                                  GL_STATIC_DRAW);
        g->glGenVertexArrays(1, &out->edgeVao);
        g->glBindVertexArray(out->edgeVao);
        g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->edgeEbo);
        g->glBindVertexArray(0);
    }

    // --- Per-instance attribute gather --------------------------------------
    // One 52-byte record per compact-list slot. The cull pass fills the
    // compact list; a compute pass copies each visible instance record here;
    // the draw reads it as instanced attributes (divisor 1), so the vertex
    // stage no longer does the compact-list + page-table + instance fetch for
    // every vertex. The gather record adds the logical instance index used by
    // selection/property lookups.
    out->slotToGeomSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     slotToGeom.size() * sizeof(uint32_t),
                                     slotToGeom.empty() ? nullptr : slotToGeom.data(),
                                     GL_STATIC_DRAW);
    out->gatherSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                 static_cast<size_t>(running) * kGatherStride,
                                 nullptr, GL_DYNAMIC_DRAW);
    auto setupGatherVao = [&](unsigned int elementBuffer, unsigned int* vaoOut) {
        if (!elementBuffer || !out->gatherSsbo) return;
        g->glGenVertexArrays(1, vaoOut);
        g->glBindVertexArray(*vaoOut);
        g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        if (out->uvVbo)
        {
            g->glBindBuffer(GL_ARRAY_BUFFER, out->uvVbo);
            g->glEnableVertexAttribArray(9);
            g->glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, 8, reinterpret_cast<void*>(0));
        }
        g->glBindBuffer(GL_ARRAY_BUFFER, out->gatherSsbo);
        const GLsizei stride = static_cast<GLsizei>(kGatherStride);
        g->glEnableVertexAttribArray(2);
        g->glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
        g->glEnableVertexAttribArray(3);
        g->glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(16));
        g->glEnableVertexAttribArray(4);
        g->glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(28));
        g->glEnableVertexAttribArray(5);
        g->glVertexAttribIPointer(5, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(32));
        // The gather record's `visible` word carries the logical instance
        // index (selection/property lookup); the draw never reads the cull
        // visibility flag.
        g->glEnableVertexAttribArray(6);
        g->glVertexAttribIPointer(6, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(36));
        g->glEnableVertexAttribArray(7);
        g->glVertexAttribIPointer(7, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(40));
        g->glEnableVertexAttribArray(8);
        g->glVertexAttribIPointer(8, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(44));
        for (unsigned int loc = 2; loc <= 8; ++loc)
            g->glVertexAttribDivisor(loc, 1);
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elementBuffer);
        g->glBindVertexArray(0);
    };
    setupGatherVao(out->ebo, &out->gatherVao);
    if (out->edgeEbo) setupGatherVao(out->edgeEbo, &out->gatherEdgeVao);

    // --- Interaction LOD proxy cube ----------------------------------------
    // 24 verts (4 per face, flat face normals), 36 indices. Winding is CCW
    // seen from outside, so backface culling (enabled for winding-unified
    // scenes) keeps the boxes visible. Oct encoding mirrors the converter
    // (quantizeMesh): e = n.xy / (|x|+|y|+|z|) for z >= 0, the mirrored
    // hemisphere fold otherwise, both scaled to int8 by 127.
    {
        struct CubeFace
        {
            float n[3];
            float v[4][3];
        };
        static const CubeFace faces[6] = {
            {{1.0f, 0.0f, 0.0f},  {{1, 0, 0}, {1, 1, 0}, {1, 1, 1}, {1, 0, 1}}},
            {{-1.0f, 0.0f, 0.0f}, {{0, 0, 0}, {0, 0, 1}, {0, 1, 1}, {0, 1, 0}}},
            {{0.0f, 1.0f, 0.0f},  {{0, 1, 0}, {0, 1, 1}, {1, 1, 1}, {1, 1, 0}}},
            {{0.0f, -1.0f, 0.0f}, {{0, 0, 0}, {1, 0, 0}, {1, 0, 1}, {0, 0, 1}}},
            {{0.0f, 0.0f, 1.0f},  {{0, 0, 1}, {1, 0, 1}, {1, 1, 1}, {0, 1, 1}}},
            {{0.0f, 0.0f, -1.0f}, {{0, 0, 0}, {0, 1, 0}, {1, 1, 0}, {1, 0, 0}}},
        };
        int16_t cubePos[24 * 3];
        int8_t cubeNrm[24 * 2];
        uint32_t cubeIdx[36];
        for (int f = 0; f < 6; ++f)
        {
            const float* n = faces[f].n;
            const float denom = std::fabs(n[0]) + std::fabs(n[1]) + std::fabs(n[2]) + 1e-8f;
            const float ex = n[0] / denom;
            const float ey = n[1] / denom;
            float ox, oy;
            if (n[2] >= 0.0f)
            {
                ox = ex;
                oy = ey;
            }
            else
            {
                ox = (1.0f - std::fabs(ey)) * (ex >= 0.0f ? 1.0f : -1.0f);
                oy = (1.0f - std::fabs(ex)) * (ey >= 0.0f ? 1.0f : -1.0f);
            }
            const int8_t nx8 = static_cast<int8_t>(
                std::lround(std::clamp(ox, -1.0f, 1.0f) * 127.0f));
            const int8_t ny8 = static_cast<int8_t>(
                std::lround(std::clamp(oy, -1.0f, 1.0f) * 127.0f));
            for (int v = 0; v < 4; ++v)
            {
                for (int c = 0; c < 3; ++c)
                {
                    // Same encoding as the converter: q = round(n*16383)-16384
                    // (q in {-16384, -1}); decodes to geom.min / min+extent.
                    cubePos[(f * 4 + v) * 3 + c] = static_cast<int16_t>(
                        std::lround(faces[f].v[v][c] * 16383.0f) - 16384);
                }
                cubeNrm[(f * 4 + v) * 2 + 0] = nx8;
                cubeNrm[(f * 4 + v) * 2 + 1] = ny8;
            }
            static const int kPattern[6] = {0, 1, 2, 0, 2, 3};
            for (int t = 0; t < 6; ++t)
                cubeIdx[f * 6 + t] = static_cast<uint32_t>(f * 4 + kPattern[t]);
        }
        out->cubePositionVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                          sizeof(cubePos), cubePos, GL_STATIC_DRAW);
        out->cubeNormalVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                        sizeof(cubeNrm), cubeNrm, GL_STATIC_DRAW);
        out->cubeEbo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER,
                                  sizeof(cubeIdx), cubeIdx, GL_STATIC_DRAW);
        g->glGenVertexArrays(1, &out->cubeVao);
        g->glBindVertexArray(out->cubeVao);
        // Same attribute layout as the model VAO, so the shared vertex
        // shader dequantizes the cube exactly like file geometry.
        g->glBindBuffer(GL_ARRAY_BUFFER, out->cubePositionVbo);
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ARRAY_BUFFER, out->cubeNormalVbo);
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->cubeEbo);
        g->glBindVertexArray(0);
    }

    // The instance array has exactly the std430 layout of InstanceRecord, so
    // the mapped bytes go straight to the GPU with no conversion step.
    // Virtualized residency (scheme 1): instance pool is chunked; page table maps
    // chunk -> resident slot. Default = identity (all resident), same layout as before.
    const uint32_t chunkSize = 65536u;
    const uint32_t chunkCount = static_cast<uint32_t>((std::max<size_t>(1, model.instanceCount()) + chunkSize - 1) / chunkSize);
    out->chunkSize = chunkSize;
    out->chunkCount = chunkCount;
    out->residentSlots = chunkCount;
    const size_t poolBytes = static_cast<size_t>(chunkCount) * chunkSize * sizeof(InstanceRecord);
    out->instanceSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER, poolBytes, nullptr, GL_DYNAMIC_DRAW);
    if (out->instanceSsbo && model.instanceBytes() > 0 && instances) {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, out->instanceSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, model.instanceBytes(), instances);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    {
        std::vector<int32_t> pageTable(chunkCount);
        for (uint32_t i = 0; i < chunkCount; ++i) pageTable[i] = static_cast<int32_t>(i); // identity
        out->pageTableSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                        pageTable.size() * sizeof(int32_t),
                                        pageTable.data(), GL_DYNAMIC_DRAW);
    }
    out->compactSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   static_cast<size_t>(running) * sizeof(uint32_t),
                                   nullptr, GL_DYNAMIC_DRAW);
    // Shared proxy instance list (binding 10): instanceCount + 1 uints,
    // element 0 = count. Dynamic like the compact list - the cull pass
    // fills it and the draw pass consumes it in the same frame.
    out->proxyListSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                    (model.instanceCount() + 1) * sizeof(uint32_t),
                                    nullptr, GL_DYNAMIC_DRAW);

    // Optional per-instance colors (4 bytes, RGBA8 packed in a uint32). A
    // dummy entry keeps the binding valid for files without the section.
    out->hasColors = model.hasColors();
    {
        const size_t colorEntries = out->hasColors ? model.instanceCount() : 1;
        const uint32_t dummyColor = 0xffffffffu;
        const void* colorSrc = out->hasColors
            ? (deferGeometry ? nullptr : static_cast<const void*>(model.colorData()))
            : static_cast<const void*>(&dummyColor);
        out->colorSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                    colorEntries * sizeof(uint32_t),
                                    colorSrc,
                                    deferGeometry ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    }

    // Per-face tri-color ranges (binding 8) + packed RGBA8 colors (binding 9).
    // Same dummy-entry convention as instance colors so the bindings are
    // always valid; reads are gated on uHasTriColors. This completes the
    // shader-side path that previously had no upload or uniform wiring.
    out->hasTriColors = model.hasTriColors();
    {
        const fvm::EdgeRange dummyRange{0, 0};
        const uint32_t dummyTri = 0xffffffffu;
        const void* rangeSrc = out->hasTriColors
            ? (deferGeometry ? nullptr : static_cast<const void*>(model.triColorRanges()))
            : static_cast<const void*>(&dummyRange);
        out->triColorRangeSsbo = makeBuffer(
            g, GL_SHADER_STORAGE_BUFFER,
            (out->hasTriColors ? model.geometryCount() : 1) * sizeof(fvm::EdgeRange),
            rangeSrc, deferGeometry ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
        const void* triSrc = out->hasTriColors
            ? (deferGeometry ? nullptr : static_cast<const void*>(model.triColors()))
            : static_cast<const void*>(&dummyTri);
        out->triColorSsbo = makeBuffer(
            g, GL_SHADER_STORAGE_BUFFER,
            (out->hasTriColors ? model.triColorCount() : 1) * sizeof(uint32_t),
            triSrc, deferGeometry ? GL_DYNAMIC_DRAW : GL_STATIC_DRAW);
    }

    // Optional texture pools (texture pipeline): GL forbids mixing internal
    // formats in one texture object, so entries are grouped into pool 0
    // (uncompressed RGBA8) and pool 1 (compressed, BC1 or BC7). Each pool is a
    // GL_TEXTURE_2D_ARRAY sized to the largest texture; the material table
    // below records each material's pool in flags bit 0.
    std::vector<uint32_t> poolOfEntry;
    if (model.hasTextures())
    {
        uint32_t maxW = 0, maxH = 0;
        for (size_t i = 0; i < model.textureCount(); ++i)
        {
            maxW = std::max(maxW, model.textureData()[i].width);
            maxH = std::max(maxH, model.textureData()[i].height);
        }
        GLint glMax = 0;
        ::glGetIntegerv(GL_MAX_TEXTURE_SIZE, &glMax);
        if (maxW > 0 && maxH > 0 && maxW <= static_cast<uint32_t>(glMax) &&
            maxH <= static_cast<uint32_t>(glMax))
        {
            // Initial pools: every texture-table entry resident (one layer
            // each) in the pool matching its storage family. The VRAM budget
            // can shrink these later via Pipeline::setTexturePoolSlots, which
            // remaps through each pool's page table.
            const size_t entries = model.textureCount();
            out->textureCount = entries;
            out->textureMaxW = maxW;
            out->textureMaxH = maxH;
            poolOfEntry.assign(entries, 0xFFFFFFFFu);
            for (size_t i = 0; i < entries; ++i)
            {
                const fvm::TextureRecord& t = model.textureData()[i];
                if (t.width == 0 || t.height == 0) continue;
                poolOfEntry[i] = UploadedBuffers::texturePoolForFormat(t.format);
            }
            for (uint32_t p = 0; p < 2; ++p)
            {
                UploadedBuffers::TexturePool& pool = out->texturePools[p];
                pool = UploadedBuffers::TexturePool{};
                size_t poolLayers = 0;
                for (size_t i = 0; i < entries; ++i)
                    if (poolOfEntry[i] == p) ++poolLayers;
                if (poolLayers == 0) continue;
                pool.format = 0;
                if (p == 1)
                {
                    // Compressed pool: one family (BC1 or BC7). Entries of the
                    // other compressed format cannot share the array and stay
                    // non-resident (their materials fall back to flat color).
                    pool.format = 2;
                    for (size_t i = 0; i < entries; ++i)
                        if (poolOfEntry[i] == 1) { pool.format = model.textureData()[i].format; break; }
                }
                pool.layers = poolLayers;
                pool.entryCount = poolLayers;
                pool.slotOfEntry.assign(entries, -1);
                pool.entryOfSlot.assign(poolLayers, -1);
                pool.lastUse.assign(entries, 0);
                std::vector<uint32_t> page(entries, 0xFFFFFFFFu);
                uint32_t layer = 0;
                for (size_t i = 0; i < entries; ++i)
                {
                    if (poolOfEntry[i] != p) continue;
                    if (pool.format != 0 && model.textureData()[i].format != pool.format) continue;
                    pool.slotOfEntry[i] = static_cast<int32_t>(layer);
                    pool.entryOfSlot[layer] = static_cast<int32_t>(i);
                    page[i] = layer;
                    ++layer;
                }

                ::glGenTextures(1, &pool.array);
                ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
                if (pool.format != 0)
                {
                    const size_t blockBytes = pool.format == 2 ? 8 : 16;
                    const size_t layerBytes = ((maxW + 3) / 4) * ((maxH + 3) / 4) * blockBytes;
                    g->glCompressedTexImage3D(
                        GL_TEXTURE_2D_ARRAY, 0,
                        pool.format == 2
                            ? 0x8C4D /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT */
                            : 0x8E8D /* GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM */,
                        static_cast<GLsizei>(maxW), static_cast<GLsizei>(maxH),
                        static_cast<GLsizei>(poolLayers), 0,
                        static_cast<GLsizei>(layerBytes * poolLayers), nullptr);
                    out->textureBytes += layerBytes * poolLayers;
                }
                else
                {
                    // sRGB internal format: the hardware converts to linear on
                    // sampling, so the shader must NOT decode again.
                    g->glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_SRGB8_ALPHA8,
                                    static_cast<GLsizei>(maxW), static_cast<GLsizei>(maxH),
                                    static_cast<GLsizei>(poolLayers), 0,
                                    GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                    out->textureBytes += static_cast<size_t>(maxW) * maxH * 4 * poolLayers;
                }
                ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
                ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
                ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
                ::glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                for (size_t i = 0; i < entries; ++i)
                {
                    if (pool.slotOfEntry[i] < 0) continue;
                    uploadTextureLayer(g, model, pool.array, static_cast<uint32_t>(i),
                                       static_cast<uint32_t>(pool.slotOfEntry[i]), pool.format);
                }
                // Mip chain for minified sampling (filters are mipmap-based).
                g->glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
                ::glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
                pool.pageSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                           std::max<size_t>(1, entries) * sizeof(uint32_t),
                                           page.data(), GL_DYNAMIC_DRAW);
            }
        }
    }

    // Optional material table (texture pipeline). Always bound: one default
    // entry when the file carries no material section, so the shader can read
    // it unconditionally under a uniform gate. flags bit 0 selects the texture
    // pool (0 = RGBA8 array, 1 = compressed array).
    {
        const size_t matCount = model.materialCount();
        std::vector<fvm::MaterialRecord> materials(std::max<size_t>(1, matCount));
        if (matCount > 0 && model.materialData())
            std::memcpy(materials.data(), model.materialData(),
                        matCount * sizeof(fvm::MaterialRecord));
        for (size_t mi = 1; mi < materials.size(); ++mi)
        {
            const uint32_t tid = materials[mi].textureId;
            if (tid == 0 || tid >= poolOfEntry.size() || poolOfEntry[tid] == 0xFFFFFFFFu)
                continue;
            materials[mi].flags = (materials[mi].flags & ~1u) |
                                  (poolOfEntry[tid] == 1 ? 1u : 0u);
        }
        out->materialCount = matCount;
        out->materialSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                       materials.size() * sizeof(fvm::MaterialRecord),
                                       materials.data(), GL_STATIC_DRAW);
    }

    // Selection mask: one uint per instance, zero-initialised. Uploaded on
    // selection changes only (see Pipeline::uploadSelection); the cull pass
    // reads it for isolate mode and the fragment shader for the tint.
    out->selectionSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                    std::max<size_t>(1, model.instanceCount()) * sizeof(uint32_t),
                                    nullptr, GL_DYNAMIC_DRAW);

    // Ring of cull outputs. Each slot owns its own count and command buffer
    // so that the CPU can read back an older frame while the GPU is still
    // working on a newer one. Only `instanceCount` is mutated at runtime and
    // it is zeroed by the reset shader before every cull dispatch.
    out->countSlotBytes = std::max<size_t>(1, out->countEntryCount()) * sizeof(uint32_t);
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        out->countSsbo[s] = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                        out->countSlotBytes, nullptr, GL_DYNAMIC_DRAW);
        out->commandSsbo[s] = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                          commands.size() * sizeof(DrawElementsIndirectCommand),
                                          commands.empty() ? nullptr : commands.data(), GL_DYNAMIC_DRAW);
    }
    out->pickCountSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     out->countSlotBytes, nullptr, GL_DYNAMIC_DRAW);
    // The pick program still uses the compact-list path, where baseInstance
    // carries the geometry id. The main commands now carry the gather offset,
    // so the pick buffer is a separate copy with the geometry-id value.
    std::vector<DrawElementsIndirectCommand> pickCommands = commands;
    for (size_t g = 0; g < model.geometryCount(); ++g)
        pickCommands[g].baseInstance = static_cast<uint32_t>(g);
    out->pickCommandSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                       pickCommands.size() * sizeof(DrawElementsIndirectCommand),
                                       pickCommands.empty() ? nullptr : pickCommands.data(), GL_DYNAMIC_DRAW);

    out->geometrySsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   geomRecords.size() * sizeof(GeometryRecord),
                                   geomRecords.empty() ? nullptr : geomRecords.data(), GL_STATIC_DRAW);
    out->geomOffsetSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     geomOffsets.size() * sizeof(uint32_t),
                                     geomOffsets.empty() ? nullptr : geomOffsets.data(), GL_STATIC_DRAW);

    // Spatial tile table + per-frame visibility flags. The tile record has
    // the byte layout of the shader's TileRecord, so the mapped bytes go
    // straight to the GPU.
    //
    // Both buffers always exist with at least one entry: accessing an SSBO
    // binding that has no buffer bound is undefined behaviour, and the cull
    // shader branches on a uniform rather than on tiles.length() precisely
    // so that files without a tile table never read an unbound block.
    out->tileCount = model.tileCount();
    if (out->tileCount > 0)
        out->tileSize = model.tileData()[0].instanceCount;
    {
        const size_t tileEntries = std::max<size_t>(1, out->tileCount);
        out->tileSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   tileEntries * sizeof(fvm::TileRecord),
                                   out->tileCount > 0 ? model.tileData() : nullptr,
                                   GL_STATIC_DRAW);
        out->tileVisibleSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                          tileEntries * sizeof(uint32_t),
                                          nullptr, GL_DYNAMIC_DRAW);
    }
    // Activation flags: one uint per tile, zero-initialized. Written every
    // frame with glBufferSubData and read by the cull shader through binding
    // 8. This used to be capped at 1024 entries (the old uniform array
    // limit); any tile beyond 1024 then had no activation gate at all, which
    // silently disabled progressive streaming for large tile tables.
    // The array is sized by the larger of the tile table and the instance
    // tileId space: legacy files (no tile table) still bucket instances by
    // tileId and the shader's legacy path gates on
    // tileActivation[inst.tileId]. Sizing by tileCount alone left that path
    // reading past a 1-entry buffer, and the per-frame upload failed with
    // GL_INVALID_BUFFER_SIZE, silently rendering legacy files empty (found
    // by round 27's legacy-file gate).
    {
        const size_t activationEntries = std::max<size_t>(
            {static_cast<size_t>(1), out->tileCount,
             static_cast<size_t>(maxTileId) + 1});
        out->tileActivationSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                             activationEntries * sizeof(uint32_t),
                                             nullptr, GL_DYNAMIC_DRAW);
    }

    // Per-tile occlusion proxies. One always-allocated dummy keeps the
    // binding valid for files from before the section existed.
    out->proxyCount = model.proxyCount();
    out->proxySsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                std::max<size_t>(1, out->proxyCount) * sizeof(fvm::ProxyBox),
                                out->proxyCount > 0 ? model.proxyData() : nullptr,
                                GL_STATIC_DRAW);

    // LOD classification counters: one uint per geometry, cleared by the
    // reset pass each frame.
    out->lodCountSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t),
                                   nullptr, GL_DYNAMIC_DRAW);

    // Exact accounting of every byte we asked the driver to allocate. This
    // is the authoritative device-memory metric on iGPUs (no NVX/ATI
    // reporting) and a cross-check against the VRAM probe elsewhere.
    const size_t activationEntries = std::max<size_t>(
        {static_cast<size_t>(1), out->tileCount,
         static_cast<size_t>(maxTileId) + 1});
    out->glBufferBytes =
        model.positionBytes() + model.normalBytes() + model.indexBytes() +
        (out->hasEdges ? model.edgeBytes() : 0) +
        model.instanceBytes() +
        static_cast<uint64_t>(running) * kGatherStride +
        static_cast<uint64_t>(running) * sizeof(uint32_t) +
        (out->hasColors ? model.instanceCount() : 1) * sizeof(uint32_t) +
        std::max<size_t>(1, model.materialCount()) * sizeof(fvm::MaterialRecord) +
        std::max<size_t>(1, model.instanceCount()) * sizeof(uint32_t) +
        static_cast<uint64_t>(running) * sizeof(uint32_t) +
        (model.instanceCount() + 1) * sizeof(uint32_t) +
        sizeof(int16_t) * 24 * 3 + sizeof(int8_t) * 24 * 2 + sizeof(uint32_t) * 36 +
        (1ull + UploadedBuffers::kFrameRingSlots) *
            (out->countSlotBytes + commands.size() * sizeof(DrawElementsIndirectCommand)) +
        geomRecords.size() * sizeof(GeometryRecord) +
        geomOffsets.size() * sizeof(uint32_t) +
        std::max<size_t>(1, out->tileCount) * (sizeof(fvm::TileRecord) + sizeof(uint32_t)) +
        activationEntries * sizeof(uint32_t) +
        std::max<size_t>(1, out->proxyCount) * sizeof(fvm::ProxyBox) +
        out->textureBytes +
        std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t);

    if (error) error->clear();
    return true;
}

} // namespace gpu
