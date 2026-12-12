#include "gpu_resources.h"

#include "instance_math.h"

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
    if (transparentGatherVao) g->glDeleteVertexArrays(1, &transparentGatherVao);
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
                                    transparentOrderSsbo, transparentCmdSsbo,
                                    transparentGatherSsbo, transparentOffsetSsbo,
                                    geometrySsbo, geomOffsetSsbo,
                                    tileSsbo, tileVisibleSsbo, tileActivationSsbo, tileDrawnSsbo,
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
    transparentGatherVao = transparentGatherSsbo = transparentOffsetSsbo = 0;
    transparentInstanceCapacity = 0;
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
    transparentOrderSsbo = transparentCmdSsbo = 0;
    tileSsbo = tileVisibleSsbo = tileActivationSsbo = proxySsbo = lodCountSsbo = 0;
    tileDrawnSsbo = 0;
    cubeVao = cubePositionVbo = cubeNormalVbo = cubeEbo = 0;
    proxyListSsbo = 0;
    pageTableSsbo = 0;
    chunkSize = 0;
    chunkCount = 0;
    residentSlots = 0;
    tileCount = 0;
}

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
            const float s = instances[i].scale;
            const float px = localCenters[gid][0] * s;
            const float py = localCenters[gid][1] * s;
            const float pz = localCenters[gid][2] * s;
            float r[9];
            fvm::instanceRotation(q, r);
            centerSum[gid][0] += r[0] * px + r[1] * py + r[2] * pz + instances[i].t[0];
            centerSum[gid][1] += r[3] * px + r[4] * py + r[5] * pz + instances[i].t[1];
            centerSum[gid][2] += r[6] * px + r[7] * py + r[8] * pz + instances[i].t[2];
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
        // gate), so it must not classify either. For compressed formats
        // (BC1/BC7) the alpha cannot be scanned cheaply, so the converter's
        // hasAlpha flag decides; RGBA8 (raw or zlib) is scanned exactly.
        const fvm::MaterialRecord* mats = model.materialData();
        std::vector<char> matTransparent(model.materialCount(), 0);
        for (size_t m = 1; m < model.materialCount(); ++m)
        {
            if (mats[m].baseColor[3] < 0.999f) { matTransparent[m] = 1; continue; }
            const uint32_t texId = mats[m].textureId;
            if (texId == 0 || texId >= model.textureCount() || !model.hasTextures())
                continue;
            const fvm::TextureRecord& tex = model.textureData()[texId];
            if (tex.format == 2 || tex.format == 3)
            {
                // Compressed blocks: trust the converter's alpha-presence flag.
                if ((tex.flags & 1u) != 0) matTransparent[m] = 1;
                continue;
            }
            const uint8_t* pixels = model.texturePixels();
            if (!pixels || static_cast<size_t>(tex.dataOffset) + tex.dataBytes > model.texturePixelBytes())
                continue;
            const size_t texels = static_cast<size_t>(tex.width) * tex.height;
            // Format 1 is zlib-compressed RGBA8 (converter default when the
            // payload shrinks): it must be inflated before the alpha scan, or
            // a translucent texture silently classifies as opaque.
            std::vector<uint8_t> inflated;
            if (tex.format == 1)
            {
                inflated.resize(texels * 4);
                uLongf dstLen = static_cast<uLongf>(inflated.size());
                if (::uncompress(inflated.data(), &dstLen, pixels + tex.dataOffset,
                                 tex.dataBytes) != Z_OK || dstLen != inflated.size())
                    continue;
                pixels = inflated.data();
            }
            else if (tex.format != 0)
            {
                continue; // BC1 carries no usable alpha
            }
            if (tex.format == 0) pixels += tex.dataOffset;
            for (size_t k = 0; k < texels; ++k)
            {
                if (pixels[k * 4 + 3] < 255u)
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
    setupModelVertexAttribs(g, *out);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);
    if (out->hasEdges && model.edgeBytes() > 0 && model.edgesBase()) {
        if (!out->edgeEbo) out->edgeEbo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER, model.edgeBytes(), model.edgesBase(), GL_STATIC_DRAW);
        if (!out->edgeVao) g->glGenVertexArrays(1, &out->edgeVao);
        g->glBindVertexArray(out->edgeVao);
        setupModelVertexAttribs(g, *out);
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->edgeEbo);
        g->glBindVertexArray(0);
    }
    rebuildGatherBuffers(g, out);
    return out->positionVbo != 0 && out->normalVbo != 0 && out->ebo != 0 && out->vao != 0;
}

void setupModelVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out)
{
    // Positions: 3 x int16, stride 6 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out.positionVbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
    // Normals: 2 x int8 (oct encoded), stride 2 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out.normalVbo);
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));
    if (out.uvVbo)
    {
        g->glBindBuffer(GL_ARRAY_BUFFER, out.uvVbo);
        g->glEnableVertexAttribArray(9);
        g->glVertexAttribPointer(9, 2, GL_FLOAT, GL_FALSE, 8, reinterpret_cast<void*>(0));
    }
}

static void setupGatherVertexAttribsFor(osg::GLExtensions* g, const UploadedBuffers& out,
                                        unsigned int instanceBuffer)
{
    setupModelVertexAttribs(g, out);
    g->glBindBuffer(GL_ARRAY_BUFFER, instanceBuffer);
    const GLsizei stride = static_cast<GLsizei>(kGatherStride);
    g->glEnableVertexAttribArray(2);
    g->glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(0));
    g->glEnableVertexAttribArray(3);
    g->glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(16));
    g->glEnableVertexAttribArray(4);
    g->glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void*>(28));
    g->glEnableVertexAttribArray(5);
    g->glVertexAttribIPointer(5, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(32));
    // The gather record's instance-index word carries the logical instance
    // index (selection/property lookup); the draw never reads the cull
    // visibility flag, property id or tile id.
    g->glEnableVertexAttribArray(6);
    g->glVertexAttribIPointer(6, 1, GL_UNSIGNED_INT, stride, reinterpret_cast<void*>(36));
    for (unsigned int loc = 2; loc <= 6; ++loc)
        g->glVertexAttribDivisor(loc, 1);
}

void setupGatherVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out)
{
    setupGatherVertexAttribsFor(g, out, out.gatherSsbo);
}

void setupTransparentGatherVertexAttribs(osg::GLExtensions* g, const UploadedBuffers& out)
{
    setupGatherVertexAttribsFor(g, out, out.transparentGatherSsbo);
}

void destroyGeometryBuffers(osg::GLExtensions* g, UploadedBuffers* out)
{
    if (!g || !out) return;
    if (out->vao) { g->glDeleteVertexArrays(1, &out->vao); out->vao = 0; }
    if (out->edgeVao) { g->glDeleteVertexArrays(1, &out->edgeVao); out->edgeVao = 0; }
    if (out->gatherVao) { g->glDeleteVertexArrays(1, &out->gatherVao); out->gatherVao = 0; }
    if (out->gatherEdgeVao) { g->glDeleteVertexArrays(1, &out->gatherEdgeVao); out->gatherEdgeVao = 0; }
    if (out->transparentGatherVao) { g->glDeleteVertexArrays(1, &out->transparentGatherVao); out->transparentGatherVao = 0; }
    const unsigned int bufs[] = {out->positionVbo, out->normalVbo, out->ebo, out->edgeEbo,
                                 out->gatherSsbo, out->slotToGeomSsbo,
                                 out->transparentGatherSsbo, out->transparentOffsetSsbo,
                                 out->transparentScratchSsbo, out->transparentScratchOffsetSsbo,
                                 out->transparentSortKeySsbo};
    for (unsigned int b : bufs) { if (b) g->glDeleteBuffers(1, &b); }
    out->positionVbo = out->normalVbo = out->ebo = out->edgeEbo = 0;
    out->gatherSsbo = out->slotToGeomSsbo = 0;
    out->transparentGatherSsbo = out->transparentOffsetSsbo = 0;
    out->transparentScratchSsbo = out->transparentScratchOffsetSsbo = 0;
    out->transparentSortKeySsbo = 0;
    out->transparentScratchCapacity = 0;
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
        setupGatherVertexAttribs(g, *out);
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, elementBuffer);
        g->glBindVertexArray(0);
    };
    setupGatherVao(out->ebo, &out->gatherVao);
    if (out->edgeEbo) setupGatherVao(out->edgeEbo, &out->gatherEdgeVao);
    buildTransparentGatherBuffers(g, out);
    return out->gatherVao != 0;
}

bool buildTransparentGatherBuffers(osg::GLExtensions* g, UploadedBuffers* out)
{
    if (!g || !out || out->transparentGeometries.empty() ||
        out->geometryCapacity.empty() || out->geometryCount == 0)
        return false;
    std::vector<uint32_t> offsets(out->geometryCount, 0);
    size_t total = 0;
    for (uint32_t geom : out->transparentGeometries)
    {
        if (geom >= out->geometryCapacity.size()) continue;
        offsets[geom] = static_cast<uint32_t>(total);
        total += out->geometryCapacity[geom];
    }
    if (total == 0) return false;

    out->transparentInstanceCapacity = total;
    out->transparentOffsetSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                            std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t),
                                            offsets.data(), GL_STATIC_DRAW);
    out->transparentGatherSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                            total * kGatherStride, nullptr, GL_DYNAMIC_DRAW);
    // Scratch for the full sort above kMaxSort: one pow2-sized block per
    // transparent geometry, so the global bitonic network never crosses
    // another geometry's data.
    {
        std::vector<uint32_t> scratchOffsets(out->geometryCount, 0);
        size_t scratchTotal = 0;
        for (uint32_t geom : out->transparentGeometries)
        {
            if (geom >= out->geometryCapacity.size()) continue;
            scratchOffsets[geom] = static_cast<uint32_t>(scratchTotal);
            uint32_t pow2 = 1;
            while (pow2 < out->geometryCapacity[geom]) pow2 <<= 1;
            scratchTotal += 2u * pow2; // ping-pong merge buffers
        }
        out->transparentScratchCapacity = scratchTotal;
        out->transparentScratchOffsetSsbo = makeBuffer(
            g, GL_SHADER_STORAGE_BUFFER,
            std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t),
            scratchOffsets.data(), GL_STATIC_DRAW);
        out->transparentScratchSsbo = makeBuffer(
            g, GL_SHADER_STORAGE_BUFFER,
            std::max<size_t>(1, scratchTotal) * kGatherStride, nullptr,
            GL_DYNAMIC_DRAW);
        // Parallel distance keys for the merge-path searches (4 B probes).
        out->transparentSortKeySsbo = makeBuffer(
            g, GL_SHADER_STORAGE_BUFFER,
            std::max<size_t>(1, scratchTotal) * sizeof(float), nullptr,
            GL_DYNAMIC_DRAW);
    }
    if (out->transparentGatherVao)
    {
        g->glDeleteVertexArrays(1, &out->transparentGatherVao);
        out->transparentGatherVao = 0;
    }
    g->glGenVertexArrays(1, &out->transparentGatherVao);
    g->glBindVertexArray(out->transparentGatherVao);
    setupTransparentGatherVertexAttribs(g, *out);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);
    return out->transparentGatherVao != 0 && out->transparentGatherSsbo != 0;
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

// Interaction LOD proxy cube: 24 verts (4 per face, flat face normals),
// 36 indices. Winding is CCW seen from outside, so backface culling
// (enabled for winding-unified scenes) keeps the boxes visible.

} // namespace gpu
