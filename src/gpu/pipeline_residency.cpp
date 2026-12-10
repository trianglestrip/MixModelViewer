#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"
#include "profile.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

#include "pipeline_internal.h"

namespace gpu {

void Pipeline::configureInstanceResidency(uint32_t chunkSize, uint32_t maxSlots)
{
    if (chunkSize == 0) chunkSize = 65536u;
    _instResidency.chunkSize = chunkSize;
    _instResidency.chunkCount = (_instSrcCount + chunkSize - 1) / chunkSize;
    _instResidency.slotCount = (maxSlots == 0) ? _instResidency.chunkCount : std::min(maxSlots, _instResidency.chunkCount);
}

void Pipeline::setInstancePoolSlots(uint32_t slots)
{
    // Recreate pool buffer sized to slots (0 = all). Real VRAM cap.
    if (!_initialized) return;
    osg::GLExtensions* g = osg::GLExtensions::Get(0, false);
    if (!g) return;
    const uint32_t cs = _instResidency.chunkSize ? _instResidency.chunkSize : 65536u;
    const uint32_t cc = (_instSrcCount + cs - 1) / cs;
    const uint32_t newSlots = (slots == 0) ? cc : std::min(slots, cc);
    if (newSlots == _instResidency.slotCount && _buffers.instanceSsbo != 0) return;
    const size_t oldPoolBytes = (size_t)_buffers.residentSlots * (size_t)_buffers.chunkSize * sizeof(InstanceRecord);
    const size_t poolBytes = (size_t)newSlots * cs * sizeof(InstanceRecord);
    // Pool contents are about to be reset (page table -> -1): the cached
    // pyramid described the old residency and must be rebuilt once refilled.
    _hizDirty = true;
    // The old pool was made resident at init/rebuild; make it non-resident
    // before deletion so the driver drops the stale GPU address. The new pool
    // is re-made resident below.
    makeBufferNonResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo);
    _instanceBufferAddr = 0;
    if (_buffers.instanceSsbo) g->glDeleteBuffers(1, &_buffers.instanceSsbo);
    _buffers.instanceSsbo = 0;
    g->glGenBuffers(1, &_buffers.instanceSsbo);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
    g->glBufferData(GL_SHADER_STORAGE_BUFFER, poolBytes, nullptr, GL_DYNAMIC_DRAW);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    _buffers.chunkSize = cs;
    _buffers.chunkCount = cc;
    _buffers.residentSlots = newSlots;
    if (_buffers.glBufferBytes >= oldPoolBytes) _buffers.glBufferBytes = _buffers.glBufferBytes - oldPoolBytes + poolBytes;
    else _buffers.glBufferBytes = poolBytes;
    _instResidency.chunkSize = cs;
    _instResidency.chunkCount = cc;
    _instResidency.slotCount = newSlots;
    _instResidency.slotOfChunk.assign(cc, -1);
    _instResidency.chunkOfSlot.assign(newSlots, -1);
    _instResidency.lastUse.assign(cc, 0);
    _instResidency.tick = 0;
    // reset page table
    std::vector<int32_t> pt(cc, -1);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pageTableSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, pt.size()*sizeof(int32_t), pt.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.instanceSsbo, &_instanceBufferAddr);
    makeBufferResidentIfSupported(_bindlessBufferSupported, _buffers.pageTableSsbo, &_pageTableBufferAddr);
}

bool Pipeline::initGeometrySlab(osg::GLExtensions* g, uint32_t chunkGeomCount, uint32_t maxSlots)
{
    configureGeometrySlab(chunkGeomCount, maxSlots);
    if (!_geomResidency.chunked || _geomResidency.chunkCount == 0) return false;
    // Compute slab slot sizes.
    uint32_t maxV=0,maxI=0,maxE=0;
    for (auto& c:_geomChunks){ maxV=std::max(maxV,c.vertexCount); maxI=std::max(maxI,c.indexCount); maxE=std::max(maxE,c.edgeCount); }
    if (maxV==0) maxV=1;
    const size_t slotVBytes = (size_t)maxV * 6;
    const size_t slotNBytes = (size_t)maxV * 2;
    const size_t slotIBytes = (size_t)std::max<uint32_t>(1,maxI) * sizeof(uint32_t);
    const size_t slotEBytes = (size_t)std::max<uint32_t>(1,maxE) * sizeof(uint32_t);
    // UV slab: same slot layout as positions (2 floats per vertex). Managed
    // here so texture sampling stays valid when geometry residency is chunked.
    const bool hasUv = _buffers.uvVbo != 0;
    const size_t slotUVBytes = (size_t)maxV * 2 * sizeof(float);
    const size_t totalV = (size_t)_geomResidency.slotCount * slotVBytes;
    const size_t totalN = (size_t)_geomResidency.slotCount * slotNBytes;
    const size_t totalI = (size_t)_geomResidency.slotCount * slotIBytes;
    const size_t totalE = (size_t)_geomResidency.slotCount * slotEBytes;
    const size_t totalUV = hasUv ? (size_t)_geomResidency.slotCount * slotUVBytes : 0;

    // Replace full-size geometry buffers with slab-sized buffers.
    const size_t oldGeomBytes = (size_t)_model.positionBytes() + _model.normalBytes() + _model.indexBytes() + (_model.hasEdges() ? _model.edgeBytes() : 0);
    destroyGeometryBuffers(g, &_buffers);
    _buffers.hasEdges = _model.hasEdges() && _model.edgeBytes() > 0;

    auto makeEmpty = [&](unsigned int target, size_t bytes) -> unsigned int {
        unsigned int b=0; g->glGenBuffers(1,&b); g->glBindBuffer(target,b);
        g->glBufferData(target, (GLsizeiptr)bytes, nullptr, GL_STATIC_DRAW);
        g->glBindBuffer(target,0); return b;
    };
    if (hasUv)
    {
        // Replace the full-size UV buffer with the slab-sized one.
        g->glDeleteBuffers(1, &_buffers.uvVbo);
        _buffers.uvVbo = 0;
    }
    _buffers.positionVbo = makeEmpty(GL_ARRAY_BUFFER, totalV);
    _buffers.normalVbo   = makeEmpty(GL_ARRAY_BUFFER, totalN);
    _buffers.ebo         = makeEmpty(GL_ELEMENT_ARRAY_BUFFER, totalI);
    if (_buffers.hasEdges) _buffers.edgeEbo = makeEmpty(GL_ELEMENT_ARRAY_BUFFER, totalE);
    if (hasUv) _buffers.uvVbo = makeEmpty(GL_ARRAY_BUFFER, totalUV);

    g->glGenVertexArrays(1, &_buffers.vao);
    g->glBindVertexArray(_buffers.vao);
    setupModelVertexAttribs(g, _buffers);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBindVertexArray(0);
    if (_buffers.hasEdges && _buffers.edgeEbo) {
        g->glGenVertexArrays(1, &_buffers.edgeVao);
        g->glBindVertexArray(_buffers.edgeVao);
        setupModelVertexAttribs(g, _buffers);
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.edgeEbo);
        g->glBindVertexArray(0);
    }
    // destroyGeometryBuffers above deleted the gather buffers/VAOs; rebuild
    // them against the slab buffers or the draw falls back to a vertex path
    // whose baseInstance meaning disagrees with the main commands.
    rebuildGatherBuffers(g, &_buffers);

    _geomResidency.slabVertexBytes = totalV + totalN + totalUV;
    _geomResidency.slabIndexBytes = totalI + totalE;
    _geomResidency.bytes = totalV + totalN + totalUV + totalI + totalE;
    _geomResidency.resident = true;
    _geomResidency.residentChunkCount = 0;
    // Fix budget accounting (upload() counted full-size geometry).
    if (_buffers.glBufferBytes >= oldGeomBytes) _buffers.glBufferBytes -= oldGeomBytes;
    _buffers.glBufferBytes += _geomResidency.bytes;

    // Invalidate every geometry record: the slab replaced the full-size
    // buffers, so the previously uploaded offsets are meaningless until a
    // chunk is (re)loaded and patchCmdBuf rewrites them. The cull shader
    // skips geometries with count == 0, so a stale record can never draw
    // another chunk's mesh.
    {
        const uint32_t zero = 0;
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
        for (size_t gi = 0; gi < _buffers.geometryCount; ++gi)
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(gi * sizeof(GeometryRecord) + sizeof(uint32_t)),
                               sizeof(uint32_t), &zero);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    // Load initial chunks (up to slot count).
    const uint32_t preload = std::min(_geomResidency.chunkCount, _geomResidency.slotCount);
    for (uint32_t c = 0; c < preload; ++c) ensureGeometryChunkResident(g, c);
    std::fprintf(stderr, "[geom-slab] chunks=%u slots=%u chunkGeom=%u maxV=%u maxI=%u slabMB=%.2f\n",
        _geomResidency.chunkCount, _geomResidency.slotCount, _geomResidency.chunkGeom, maxV, maxI,
        (double)_geomResidency.bytes / (1024.0*1024.0));
    return true;
}

void Pipeline::configureGeometrySlab(uint32_t chunkGeomCount, uint32_t maxSlots)
{
    _geomResidency.chunked = false;
    _geomChunks.clear();
    _geomRecordsOrig.clear();
    _geomResidency.slotOfChunk.clear();
    _geomResidency.chunkOfSlot.clear();
    _geomResidency.lastUse.clear();
    _geomResidency.chunkGeom = std::max<uint32_t>(1, chunkGeomCount);
    const uint32_t G = _model.geometryCount();
    if (G == 0) return;
    const uint32_t cc = (G + _geomResidency.chunkGeom - 1) / _geomResidency.chunkGeom;
    _geomResidency.chunkCount = cc;
    _geomResidency.slotCount = std::min<uint32_t>(cc, std::max<uint32_t>(1, maxSlots));
    _geomChunks.resize(cc);
    // Capture original records/commands from CPU side by rebuilding from model.
    _geomRecordsOrig.resize(G);
    // Build per-geom original records (same as upload()).
    for (uint32_t gix = 0; gix < G; ++gix) {
        const auto gv = _model.geometry(gix);
        GeometryRecord rec{};
        rec.firstIndex = static_cast<uint32_t>(gv.indices - _model.indicesBase());
        rec.count = static_cast<uint32_t>(gv.indexCount);
        rec.baseVertex = static_cast<uint32_t>((gv.positions - _model.positionsBase()) / 3);
        rec.padding = 0;
        rec.min[0]=gv.min[0]; rec.min[1]=gv.min[1]; rec.min[2]=gv.min[2]; rec.min[3]=0;
        rec.extent[0]=gv.extent[0]; rec.extent[1]=gv.extent[1]; rec.extent[2]=gv.extent[2]; rec.extent[3]=0;
        _geomRecordsOrig[gix]=rec;
    }
    for (uint32_t c=0;c<cc;++c){
        GeomChunkInfo ci{}; ci.firstGeom=c*_geomResidency.chunkGeom; ci.geomCount=std::min(_geomResidency.chunkGeom, G-ci.firstGeom);
        // derive vertex/index/edge ranges from source geometries (contiguous by construction)
        const auto g0=_model.geometry(ci.firstGeom);
        const auto g1=_model.geometry(ci.firstGeom+ci.geomCount-1);
        ci.vertexStart = static_cast<uint32_t>((g0.positions - _model.positionsBase()) / 3);
        const uint32_t v1 = static_cast<uint32_t>((g1.positions - _model.positionsBase()) / 3);
        ci.vertexCount = (v1 + (uint32_t)g1.positionCount) - ci.vertexStart;
        ci.indexStart = static_cast<uint32_t>(g0.indices - _model.indicesBase());
        const uint32_t i1 = static_cast<uint32_t>(g1.indices - _model.indicesBase());
        ci.indexCount = (i1 + (uint32_t)g1.indexCount) - ci.indexStart;
        ci.edgeStart = (g0.edges && _model.edgesBase()) ? static_cast<uint32_t>(g0.edges - _model.edgesBase()) : 0;
        const uint32_t e1 = (g1.edges && _model.edgesBase()) ? static_cast<uint32_t>(g1.edges - _model.edgesBase()) : 0;
        ci.edgeCount = (e1 + (uint32_t)g1.edgeCount * 2u) - ci.edgeStart;
        _geomChunks[c]=ci;
    }
    _geomResidency.slotOfChunk.assign(cc, -1);
    _geomResidency.chunkOfSlot.assign(_geomResidency.slotCount, -1);
    _geomResidency.lastUse.assign(cc, 0);
    _geomResidency.tick = 0;
    _geomResidency.residentChunkCount = 0;
    _geomResidency.chunked = true;

    // Precompute tile -> unique geometry chunk ids once. Every per-frame
    // activation scan then touches chunks per tile, not instances per tile.
    _tileChunks.clear();
    if (_tileSrc && _instSrc && _tileSrcCount > 0)
    {
        _tileChunks.resize(_tileSrcCount);
        for (size_t t = 0; t < _tileSrcCount; ++t)
        {
            std::vector<uint32_t>& list = _tileChunks[t];
            const auto& tr = _tileSrc[t];
            for (uint32_t i = 0; i < tr.instanceCount; ++i)
            {
                const uint32_t gi = _instSrc[tr.instanceOffset + i].geometryId;
                list.push_back(gi / _geomResidency.chunkGeom);
            }
            std::sort(list.begin(), list.end());
            list.erase(std::unique(list.begin(), list.end()), list.end());
        }
    }
}

bool Pipeline::ensureGeometryChunkResident(osg::GLExtensions* g, uint32_t chunkIdx)
{
    if (!_geomResidency.chunked || chunkIdx >= _geomResidency.chunkCount) return !_geomResidency.chunked;
    if (_geomResidency.slotOfChunk[chunkIdx] >= 0) { _geomResidency.lastUse[chunkIdx] = _geomResidency.tick; return true; }
    // find free slot or evict LRU
    int slot = -1;
    for (uint32_t s=0;s<_geomResidency.slotCount;++s) { if (_geomResidency.chunkOfSlot[s] < 0) { slot=(int)s; break; } }
    if (slot < 0) {
        // Priority-aware LRU: evict the lowest scheduler priority first (the
        // chunk the current view cares about least), oldest use as tie-break.
        // With no priority information every entry is 0 and this is plain LRU.
        uint32_t victim=UINT32_MAX; uint64_t best=UINT64_MAX; float bestPrio=0.0f;
        for (uint32_t c=0;c<_geomResidency.chunkCount;++c){
            if(_geomResidency.slotOfChunk[c]<0) continue;
            if(_geomResidency.lastUse[c]==_geomResidency.tick) continue;
            const float pr = c < _geomResidency.chunkPriority.size() ? _geomResidency.chunkPriority[c] : 0.0f;
            if (victim==UINT32_MAX || pr < bestPrio || (pr == bestPrio && _geomResidency.lastUse[c] < best)) {
                victim=c; best=_geomResidency.lastUse[c]; bestPrio=pr;
            }
        }
        if (victim==UINT32_MAX) return false;
        slot = _geomResidency.slotOfChunk[victim];
        _geomResidency.slotOfChunk[victim] = -1;
        _geomResidency.chunkOfSlot[slot] = -1;
        if (_geomResidency.residentChunkCount>0) --_geomResidency.residentChunkCount;
        ++_geomResidency.evictions;
        ++_geomResidency.evictionsThisFrame;
        // Geometry content changed: a static-camera cached Hi-Z pyramid can
        // no longer be trusted (the evicted mesh may reappear elsewhere).
        _hizDirty = true;
        // Invalidate the evicted chunk's geometries: the slot's data now
        // belongs to another chunk, so a stale GeometryRecord would draw the
        // wrong mesh. The cull shader skips geometries with count == 0, and a
        // later reload rewrites the record (patchCmdBuf) with a valid count.
        const auto& evicted = _geomChunks[victim];
        const uint32_t zero = 0;
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
        for (uint32_t gi = evicted.firstGeom; gi < evicted.firstGeom + evicted.geomCount; ++gi)
        {
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(gi * sizeof(GeometryRecord) + sizeof(uint32_t)),
                               sizeof(uint32_t), &zero);
        }
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    const auto& ci = _geomChunks[chunkIdx];
    // Slot layout: slot s owns the same max-sized region per chunk? Use per-chunk dedicated offset = chunkIdx in full buffer? No.
    // Real VRAM-bound slab: use fixed slot regions sized to max chunk.
    // Compute max chunk sizes.
    uint32_t maxV=0,maxI=0,maxE=0; for(auto& c:_geomChunks){ maxV=std::max(maxV,c.vertexCount); maxI=std::max(maxI,c.indexCount); maxE=std::max(maxE,c.edgeCount);}
    const size_t slotVBytes = (size_t)maxV * 6; // int16*3
    const size_t slotNBytes = (size_t)maxV * 2; // int8*2
    const size_t slotIBytes = (size_t)maxI * sizeof(uint32_t);
    const size_t slotEBytes = (size_t)maxE * sizeof(uint32_t);
    const size_t vDst = (size_t)slot * slotVBytes;
    const size_t nDst = (size_t)slot * slotNBytes;
    const size_t iDst = (size_t)slot * slotIBytes;
    const size_t eDst = (size_t)slot * slotEBytes;
    // Upload source ranges into slot.
    const uint8_t* posBase = reinterpret_cast<const uint8_t*>(_model.positionsBase());
    const uint8_t* nrmBase = reinterpret_cast<const uint8_t*>(_model.normalsBase());
    const uint8_t* idxBase = reinterpret_cast<const uint8_t*>(_model.indicesBase());
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)vDst, (GLsizeiptr)((size_t)ci.vertexCount*6), posBase + (size_t)ci.vertexStart*6);
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)nDst, (GLsizeiptr)((size_t)ci.vertexCount*2), nrmBase + (size_t)ci.vertexStart*2);
    // UV slab for this chunk (same slot layout as positions, 2 floats/vertex).
    if (_buffers.uvVbo && _model.hasUvs() && _model.uvData()) {
        const uint8_t* uvBase = reinterpret_cast<const uint8_t*>(_model.uvData());
        const size_t uvDst = (size_t)slot * ((size_t)maxV * 2 * sizeof(float));
        g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.uvVbo);
        g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)uvDst,
                           (GLsizeiptr)((size_t)ci.vertexCount * 2 * sizeof(float)),
                           uvBase + (size_t)ci.vertexStart * 2 * sizeof(float));
    }
    g->glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)iDst, (GLsizeiptr)((size_t)ci.indexCount*sizeof(uint32_t)), idxBase + (size_t)ci.indexStart*sizeof(uint32_t));
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    if (_buffers.edgeEbo && _model.hasEdges() && _model.edgesBase()) {
        const uint8_t* eBase = reinterpret_cast<const uint8_t*>(_model.edgesBase());
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.edgeEbo);
        g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)eDst, (GLsizeiptr)((size_t)ci.edgeCount*sizeof(uint32_t)), eBase + (size_t)ci.edgeStart*sizeof(uint32_t));
        g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }
    // Remap geometry records for this chunk.
    std::vector<GeometryRecord> recs(ci.geomCount);
    for (uint32_t i=0;i<ci.geomCount;++i){
        const uint32_t gi = ci.firstGeom+i;
        recs[i]=_geomRecordsOrig[gi];
        const uint32_t vDelta = _geomRecordsOrig[gi].baseVertex - ci.vertexStart;
        const uint32_t iDelta = _geomRecordsOrig[gi].firstIndex - ci.indexStart;
        recs[i].baseVertex = (uint32_t)((size_t)slot*maxV + vDelta);
        recs[i].firstIndex = (uint32_t)((size_t)slot*maxI + iDelta);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(GeometryRecord)), (GLsizeiptr)(recs.size()*sizeof(GeometryRecord)), recs.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    // Remap commands for this chunk (main and pick command buffers; all slots).
    // Commands layout: [0..G) tris, [G..2G) edges, [2G] proxy.
    auto patchCmdBuf=[&](unsigned int buf){
        if(!buf) return;
        std::vector<DrawElementsIndirectCommand> cmds(ci.geomCount);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
        // read existing commands for this chunk
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(DrawElementsIndirectCommand)), (GLsizeiptr)(cmds.size()*sizeof(DrawElementsIndirectCommand)), cmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){ cmds[i].baseVertex=recs[i].baseVertex; cmds[i].firstIndex=recs[i].firstIndex; }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)(ci.firstGeom*sizeof(DrawElementsIndirectCommand)), (GLsizeiptr)(cmds.size()*sizeof(DrawElementsIndirectCommand)), cmds.data());
        // edge commands
        std::vector<DrawElementsIndirectCommand> ecmds(ci.geomCount);
        const size_t edgeOff = (_model.geometryCount() + ci.firstGeom) * sizeof(DrawElementsIndirectCommand);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)edgeOff, (GLsizeiptr)(ecmds.size()*sizeof(DrawElementsIndirectCommand)), ecmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){
            const auto gv=_model.geometry(ci.firstGeom+i);
            const uint32_t edgeOffGeom = (gv.edges && _model.edgesBase()) ? static_cast<uint32_t>(gv.edges - _model.edgesBase()) : ci.edgeStart;
            const uint32_t eDelta = edgeOffGeom - ci.edgeStart;
            ecmds[i].baseVertex=recs[i].baseVertex;
            ecmds[i].firstIndex=(uint32_t)((size_t)slot*maxE + eDelta);
        }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)edgeOff, (GLsizeiptr)(ecmds.size()*sizeof(DrawElementsIndirectCommand)), ecmds.data());
        // Rescue triangle segment: mirrors the pass-1 triangles, so the same
        // slab remap (baseVertex/firstIndex) applies.
        std::vector<DrawElementsIndirectCommand> rcmds(ci.geomCount);
        const size_t rescueOff = (_buffers.rescueTriangleCommandIndex() + ci.firstGeom) * sizeof(DrawElementsIndirectCommand);
        g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)rescueOff, (GLsizeiptr)(rcmds.size()*sizeof(DrawElementsIndirectCommand)), rcmds.data());
        for(uint32_t i=0;i<ci.geomCount;++i){ rcmds[i].baseVertex=recs[i].baseVertex; rcmds[i].firstIndex=recs[i].firstIndex; }
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)rescueOff, (GLsizeiptr)(rcmds.size()*sizeof(DrawElementsIndirectCommand)), rcmds.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    };
    for(int k=0;k<UploadedBuffers::kFrameRingSlots;++k) patchCmdBuf(_buffers.commandSsbo[k]);
    patchCmdBuf(_buffers.pickCommandSsbo);

    _geomResidency.slotOfChunk[chunkIdx]=slot;
    _geomResidency.chunkOfSlot[slot]=(int32_t)chunkIdx;
    _geomResidency.lastUse[chunkIdx]=_geomResidency.tick;
    ++_geomResidency.loads;
    ++_geomResidency.loadsThisFrame;
    ++_geomResidency.residentChunkCount;
    _geomResidency.slabVertexBytes = (size_t)_geomResidency.slotCount * slotVBytes;
    _geomResidency.slabIndexBytes = (size_t)_geomResidency.slotCount * slotIBytes;
    return true;
}

size_t Pipeline::geometrySlabSlotBytes() const
{
    uint32_t maxV = 0, maxI = 0, maxE = 0;
    for (const auto& c : _geomChunks)
    {
        maxV = std::max(maxV, c.vertexCount);
        maxI = std::max(maxI, c.indexCount);
        maxE = std::max(maxE, c.edgeCount);
    }
    if (maxV == 0) return 0;
    return static_cast<size_t>(maxV) * 6 + static_cast<size_t>(maxV) * 2 +
           static_cast<size_t>(std::max(maxI, 1u)) * sizeof(uint32_t) +
           static_cast<size_t>(std::max(maxE, 1u)) * sizeof(uint32_t);
}

uint32_t Pipeline::ensureGeometryForActive(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation)
{
    if (!_geomResidency.chunked) return 0;
    FVM_SCOPED_TIMER("geom_active");
    ++_geomResidency.tick;
    _geomResidency.loadsThisFrame = 0;
    _geomResidency.evictionsThisFrame = 0;
    _geomResidency.scanItemsThisFrame = 0;
    uint32_t loaded=0;
    // Simple: ensure all chunks that contain any geometry referenced by active instances.
    // Minimal safe: load all chunks (small models) / or load based on geometry ids present.
    // We approximate by loading chunks for active tiles via tile->instance range -> geometry ids.
    std::vector<uint8_t> need(_geomResidency.chunkCount, 0);
    // Cross-module priority: the highest scheduler priority among the active
    // tiles that reference a chunk decides its load order, so the chunks the
    // user is actually looking at become resident first under a slot cap.
    // Stored on the residency manager: the eviction policy consumes it too.
    std::vector<float>& chunkPriority = _geomResidency.chunkPriority;
    if (chunkPriority.size() != _geomResidency.chunkCount)
        chunkPriority.assign(_geomResidency.chunkCount, 0.0f);
    std::fill(chunkPriority.begin(), chunkPriority.end(), 0.0f);
    const bool hasTilePriority = _tileLoadPriority.size() >= _tileSrcCount;
    if (_tileSrc && _tileSrcCount>0 && _instSrc && _tileChunks.size() == _tileSrcCount) {
        // Precomputed mapping: O(active tiles x chunks per tile).
        for (size_t t=0; t<tileActivation.size() && t<_tileSrcCount; ++t) {
            if (!tileActivation[t]) continue;
            const float prio = hasTilePriority ? _tileLoadPriority[t] : 0.0f;
            for (uint32_t c : _tileChunks[t]) {
                ++_geomResidency.scanItemsThisFrame;
                if (c < need.size()) { need[c]=1; chunkPriority[c]=std::max(chunkPriority[c], prio); }
            }
        }
    } else if (_tileSrc && _tileSrcCount>0 && _instSrc) {
        // Fallback (mapping not built): per-instance scan.
        for (size_t t=0; t<tileActivation.size() && t<_tileSrcCount; ++t) {
            if (!tileActivation[t]) continue;
            const float prio = hasTilePriority ? _tileLoadPriority[t] : 0.0f;
            const auto& tr=_tileSrc[t];
            for (uint32_t i=0;i<tr.instanceCount;++i){
                ++_geomResidency.scanItemsThisFrame;
                uint32_t gi=_instSrc[tr.instanceOffset+i].geometryId;
                uint32_t c=gi/_geomResidency.chunkGeom;
                if(c<need.size()) { need[c]=1; chunkPriority[c]=std::max(chunkPriority[c], prio); }
            }
        }
    } else {
        for(auto &v:need) v=1;
    }
    // Load order: scheduler priority descending, then chunk id.
    std::vector<uint32_t> loadOrder;
    loadOrder.reserve(_geomResidency.chunkCount);
    for(uint32_t c=0;c<_geomResidency.chunkCount;++c)
        if(need[c]) loadOrder.push_back(c);
    std::sort(loadOrder.begin(), loadOrder.end(), [&](uint32_t a, uint32_t b){
        if (chunkPriority[a] != chunkPriority[b]) return chunkPriority[a] > chunkPriority[b];
        return a < b;
    });
    // Per-frame load budget (0 = unlimited): load only the allowed number of
    // NEW chunks; the rest keep using the shader's missing-chunk fallback
    // until a later frame.
    uint32_t remaining = _geomResidency.maxLoadsPerFrame;
    for(uint32_t c : loadOrder){
        if(_geomResidency.slotOfChunk[c]<0){
            if (_geomResidency.maxLoadsPerFrame > 0)
            {
                if (remaining == 0) break;
                --remaining;
            }
            ++loaded;
        }
        ensureGeometryChunkResident(g,c);
    }
    return loaded;
}

void Pipeline::evictGeometryBuffers(osg::GLExtensions* g)
{
    if (!_initialized) return;
    if (_geomResidency.chunked) {
        // Evict all chunk slots (keep slab buffers allocated for reuse).
        for (uint32_t c=0;c<_geomResidency.chunkCount;++c) _geomResidency.slotOfChunk[c] = -1;
        for (uint32_t s=0;s<_geomResidency.slotCount;++s) _geomResidency.chunkOfSlot[s] = -1;
        _geomResidency.residentChunkCount = 0;
        _geomResidency.resident = false;
        ++_geomResidency.evictions;
        return;
    }
    if (!_geomResidency.resident) return;
    destroyGeometryBuffers(g, &_buffers);
    _geomResidency.resident = false;
    ++_geomResidency.evictions;
}

bool Pipeline::ensureGeometryResident(osg::GLExtensions* g)
{
    if (_geomResidency.chunked) {
        _geomResidency.resident = true;
        if (_geomResidency.residentChunkCount == 0) {
            // Preload chunks up to slot cap; rest load on demand in render.
            const uint32_t preload = std::min(_geomResidency.chunkCount, _geomResidency.slotCount);
            for (uint32_t c = 0; c < preload; ++c) ensureGeometryChunkResident(g, c);
        }
        return true;
    }
    if (_geomResidency.resident) return true;
    if (!_initialized) return false;
    // Re-upload geometry buffers from mmap'd model.
    _buffers.hasEdges = _model.hasEdges() && _model.edgeBytes() > 0;
    if (!uploadGeometryBuffers(g, _model, &_buffers)) return false;
    _geomResidency.resident = true;
    ++_geomResidency.loads;
    return true;
}

void Pipeline::setTexturePoolSlots(osg::GLExtensions* g, uint32_t slots)
{
    auto& tx = _buffers;
    if (!g || tx.textureCount == 0) return;
    const size_t oldBytes = tx.textureBytes;
    for (uint32_t p = 0; p < 2; ++p)
    {
        auto& pool = tx.texturePools[p];
        if (pool.array == 0) continue;
        const uint32_t n = std::max<uint32_t>(
            1, std::min<uint32_t>(slots, static_cast<uint32_t>(pool.entryCount)));
        if (n == pool.layers) continue;
        // Recreate the array with fewer layers. Contents are reloaded on
        // demand by ensureTexturesResident (the FVM pixels stay mapped).
        ::glDeleteTextures(1, &pool.array);
        ::glGenTextures(1, &pool.array);
        ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
        if (pool.format != 0)
        {
            const size_t blockBytes = pool.format == 2 ? 8 : 16;
            const size_t layerBytes = ((tx.textureMaxW + 3) / 4) * ((tx.textureMaxH + 3) / 4) * blockBytes;
            g->glCompressedTexImage3D(
                GL_TEXTURE_2D_ARRAY, 0,
                pool.format == 2
                    ? 0x8C4D /* GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT */
                    : 0x8E8D /* GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM */,
                static_cast<GLsizei>(tx.textureMaxW), static_cast<GLsizei>(tx.textureMaxH),
                static_cast<GLsizei>(n), 0, static_cast<GLsizei>(layerBytes * n), nullptr);
        }
        else
        {
            g->glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_SRGB8_ALPHA8,
                            static_cast<GLsizei>(tx.textureMaxW),
                            static_cast<GLsizei>(tx.textureMaxH),
                            static_cast<GLsizei>(n), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_REPEAT);
        ::glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_REPEAT);
        ::glBindTexture(GL_TEXTURE_2D_ARRAY, 0);

        pool.layers = n;
        pool.slotOfEntry.assign(tx.textureCount, -1);
        pool.entryOfSlot.assign(n, -1);
        pool.lastUse.assign(tx.textureCount, 0);
        std::vector<uint32_t> page(tx.textureCount, 0xFFFFFFFFu);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(page.size() * sizeof(uint32_t)), page.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }
    tx.textureTick = 0;

    // Recompute the pool footprint from the new layer counts.
    size_t newBytes = 0;
    for (const auto& pool : tx.texturePools)
    {
        if (pool.array == 0) continue;
        if (pool.format != 0)
        {
            const size_t blockBytes = pool.format == 2 ? 8 : 16;
            newBytes += ((tx.textureMaxW + 3) / 4) * ((tx.textureMaxH + 3) / 4) * blockBytes * pool.layers;
        }
        else
        {
            newBytes += static_cast<size_t>(tx.textureMaxW) * tx.textureMaxH * 4 * pool.layers;
        }
    }
    tx.textureBytes = newBytes;
    if (newBytes >= oldBytes)
        tx.glBufferBytes += newBytes - oldBytes;
    else
        tx.glBufferBytes -= oldBytes - newBytes;
}

void Pipeline::ensureTexturesResident(osg::GLExtensions* g)
{
    auto& tx = _buffers;
    if (!g || tx.textureCount == 0 || !_model.textureData()) return;
    const fvm::MaterialRecord* mats = _model.materialData();
    const size_t matCount = _model.materialCount();
    if (!mats || matCount == 0) return;
    // A texture lives in the pool matching its storage family.
    auto poolForTexture = [&](uint32_t tid) -> uint32_t {
        if (tid >= tx.textureCount) return 0;
        return UploadedBuffers::texturePoolForFormat(_model.textureData()[tid].format);
    };

    // Entries referenced by a material. The tile-priority pass in render()
    // touches them in importance order; when it did not run (e.g. no tiles)
    // fall back to material-table order.
    bool anyTouched = false;
    for (uint32_t p = 0; p < 2 && !anyTouched; ++p)
    {
        const auto& pool = tx.texturePools[p];
        for (uint32_t tid = 1; tid < static_cast<uint32_t>(tx.textureCount); ++tid)
            if (tid < pool.lastUse.size() && pool.lastUse[tid] != 0) { anyTouched = true; break; }
    }
    if (!anyTouched)
    {
        for (size_t mi = 1; mi < matCount; ++mi)
        {
            const uint32_t tid = mats[mi].textureId;
            if (tid == 0 || tid >= tx.textureCount) continue;
            auto& pool = tx.texturePools[poolForTexture(tid)];
            if (tid < pool.lastUse.size()) pool.lastUse[tid] = ++tx.textureTick;
        }
    }

    for (uint32_t p = 0; p < 2; ++p)
    {
        auto& pool = tx.texturePools[p];
        if (pool.array == 0) continue;
        // Load the most important missing entries first (highest lastUse).
        std::vector<uint32_t> missing;
        for (uint32_t tid = 1; tid < static_cast<uint32_t>(tx.textureCount); ++tid)
        {
            if (poolForTexture(tid) != p) continue;
            if (tid >= pool.lastUse.size() || pool.lastUse[tid] == 0) continue;
            if (pool.slotOfEntry[tid] < 0) missing.push_back(tid);
        }
        if (missing.empty()) continue;
        std::sort(missing.begin(), missing.end(), [&](uint32_t a, uint32_t b){
            if (pool.lastUse[a] != pool.lastUse[b])
                return pool.lastUse[a] > pool.lastUse[b];
            return a < b;
        });

        bool uploaded = false;
        for (uint32_t tid : missing)
        {
            int slot = -1;
            uint32_t evicted = UINT32_MAX;
            for (size_t s = 0; s < pool.layers; ++s)
                if (pool.entryOfSlot[s] < 0) { slot = static_cast<int>(s); break; }
            if (slot < 0)
            {
                // LRU victim among this pool's resident entries.
                uint32_t victim = UINT32_MAX;
                uint64_t best = UINT64_MAX;
                for (size_t s = 0; s < pool.layers; ++s)
                {
                    const int32_t e = pool.entryOfSlot[s];
                    if (e < 0) continue;
                    if (pool.lastUse[e] < best) { best = pool.lastUse[e]; victim = static_cast<uint32_t>(e); }
                }
                if (victim == UINT32_MAX) break;
                slot = pool.slotOfEntry[victim];
                evicted = victim;
            }
            if (!uploadTextureLayer(g, _model, pool.array, tid,
                                    static_cast<uint32_t>(slot), pool.format))
            {
                // Roll back the tentative eviction: mappings stay committed
                // only after a successful upload, otherwise the victim's
                // page-table entry would keep pointing at a layer that is
                // about to be (or partially was) overwritten.
                continue;
            }
            if (evicted != UINT32_MAX)
            {
                pool.slotOfEntry[evicted] = -1;
                // Invalidate the victim in the page table NOW: until this
                // write lands the shader maps the victim to this slot and
                // samples the new texture under the victim's id.
                const uint32_t invalid = 0xFFFFFFFFu;
                g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
                g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                   static_cast<GLintptr>(evicted * sizeof(uint32_t)),
                                   sizeof(uint32_t), &invalid);
                g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
            pool.slotOfEntry[tid] = slot;
            pool.entryOfSlot[slot] = static_cast<int32_t>(tid);
            const uint32_t layer = static_cast<uint32_t>(slot);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, pool.pageSsbo);
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               static_cast<GLintptr>(tid * sizeof(uint32_t)),
                               sizeof(uint32_t), &layer);
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            uploaded = true;
        }
        if (uploaded)
        {
            ::glBindTexture(GL_TEXTURE_2D_ARRAY, pool.array);
            g->glGenerateMipmap(GL_TEXTURE_2D_ARRAY);
            ::glBindTexture(GL_TEXTURE_2D_ARRAY, 0);
        }
    }
}

void Pipeline::setTileLoadPriority(const std::vector<float>* priorities)
{
    if (priorities && !priorities->empty())
        _tileLoadPriority = *priorities;
    else
        _tileLoadPriority.clear();
}

bool Pipeline::tileInstanceChunksResident(uint32_t tile) const
{
    if (_instResidency.chunkCount == 0 || _instResidency.chunkSize == 0 ||
        !_tileSrc || tile >= _tileSrcCount)
        return true;
    const auto& tr = _tileSrc[tile];
    if (tr.instanceCount == 0) return true;
    const uint32_t first = tr.instanceOffset / _instResidency.chunkSize;
    const uint32_t last = (tr.instanceOffset + tr.instanceCount - 1) / _instResidency.chunkSize;
    for (uint32_t c = first; c <= last && c < _instResidency.chunkCount; ++c)
        if (_instResidency.slotOfChunk[c] < 0) return false;
    return true;
}

uint32_t Pipeline::ensureChunksForActivation(osg::GLExtensions* g, const fvm::Model& model, const std::vector<uint8_t>& activation)
{
    if (!_instSrc || _instResidency.chunkCount == 0) return 0;
    ++_instResidency.tick;
    _instResidency.loadsThisFrame = 0;
    uint32_t loaded = 0;
    const auto* tiles = model.tileData();
    const size_t tileCount = model.tileCount();
    if (tiles && tileCount > 0) {
        for (size_t t = 0; t < activation.size() && t < tileCount; ++t) {
            if (!activation[t]) continue;
            loaded += ensureInstanceChunksResident(g, tiles[t].instanceOffset, tiles[t].instanceOffset + tiles[t].instanceCount);
        }
    } else {
        loaded += ensureInstanceChunksResident(g, 0, _instSrcCount);
    }
    // A newly resident chunk adds geometry the cached pyramid never saw.
    if (loaded > 0) _hizDirty = true;
    // upload page table once if needed
    return loaded;
}

// Issues the staged PBO -> instance SSBO copy of the deferred job once its
// PBO fence is ready. Sets *changed when the page table must be rewritten.
void Pipeline::flushDeferredUpload(osg::GLExtensions* g, bool* changed)
{
    if (!_deferredUpload.active) return;
    const int ps = _deferredUpload.pboSlot;
    if (ps < 0 || _uploadFence[ps] != nullptr) return; // PBO still in flight
    using CopyBufProc = void(APIENTRY*)(unsigned int, unsigned int, long long, long long, long long);
    static auto copyBuf = reinterpret_cast<CopyBufProc>(wglGetProcAddress("glCopyBufferSubData"));
    g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[ps]);
    g->glBindBuffer(0x8F37u /*GL_COPY_WRITE_BUFFER*/, _buffers.instanceSsbo);
    if (copyBuf)
        copyBuf(0x8F36u, 0x8F37u, 0, (long long)_deferredUpload.dstBytes,
                (long long)_deferredUpload.srcBytes);
    g->glBindBuffer(0x8F36u, 0);
    g->glBindBuffer(0x8F37u, 0);
    // The staged copy landed pristine source data; re-apply visibility
    // overrides recorded while this chunk was away.
    if (_deferredUpload.chunk < _instResidency.slotOfChunk.size())
        applyVisibleOverrides(g, _deferredUpload.chunk,
                              _instResidency.slotOfChunk[_deferredUpload.chunk]);
    // Chunk content changed on the GPU; mark the static-camera pyramid dirty.
    _hizDirty = true;
    // Fence exactly this PBO slot: the next staging into it waits for the copy.
    using FenceProc = void*(APIENTRY*)(unsigned int, unsigned int);
    static auto fenceSync = reinterpret_cast<FenceProc>(wglGetProcAddress("glFenceSync"));
    if (fenceSync && _uploadFence[ps] == nullptr)
        _uploadFence[ps] = fenceSync(0x9117u /*GL_SYNC_GPU_COMMANDS_COMPLETE*/, 0);
    ++_instResidency.loads;
    ++_instResidency.loadsThisFrame;
    ++_instResidency.uploads;
    _instResidency.uploadBytes += _deferredUpload.srcBytes;
    _deferredUpload = DeferredUpload{};
    if (changed) *changed = true;
}

uint32_t Pipeline::ensureInstanceChunksResident(osg::GLExtensions* g, uint32_t begin, uint32_t end)
{
    if (!_instSrc || _instResidency.chunkCount == 0 || !g) return 0;
    using GLsyncPtr = void*;
    using WaitSyncProc = unsigned int(APIENTRY*)(GLsyncPtr, unsigned int, unsigned long long);
    using DeleteSyncProc = void(APIENTRY*)(GLsyncPtr);
    using FenceProc = void*(APIENTRY*)(unsigned int, unsigned int);
    static auto waitSync = reinterpret_cast<WaitSyncProc>(wglGetProcAddress("glClientWaitSync"));
    static auto deleteSync = reinterpret_cast<DeleteSyncProc>(wglGetProcAddress("glDeleteSync"));
    static auto fenceSync = reinterpret_cast<FenceProc>(wglGetProcAddress("glFenceSync"));
    // Non-blocking poll of in-flight upload fences (double-buffered PBO slots).
    for (int i = 0; i < 2; ++i) {
        if (!_uploadFence[i] || !waitSync || !deleteSync) continue;
        const unsigned int r = waitSync((GLsyncPtr)_uploadFence[i], 0x00000001u /*GL_SYNC_FLUSH_COMMANDS_BIT*/, 0ull);
        if (r == 0x911Au /*ALREADY_SIGNALED*/ || r == 0x911Cu /*CONDITION_SATISFIED*/) {
            deleteSync((GLsyncPtr)_uploadFence[i]);
            _uploadFence[i] = nullptr;
            ++_instResidency.fenceCompleted;
        }
    }

    if (end > _instSrcCount) end = _instSrcCount;
    if (begin >= end) return 0;
    const uint32_t cs = _instResidency.chunkSize;
    const uint32_t first = begin / cs;
    const uint32_t last = (end - 1) / cs;
    uint32_t loaded = 0;
    if (_instResidency.tick == 0) ++_instResidency.tick;
    bool changed = false;
    _instResidency.pendingChunks = 0;
    _instResidency.pendingBytes = 0;
    _instResidency.frameUploadMs = 0.0;
    // Deferred mode: finish the copy staged by a previous call first.
    flushDeferredUpload(g, &changed);

    // Explicit prioritized queue: missing chunks in [first,last], priority = distance from range front (stable).
    _instUploadQueue.clear();
    for (uint32_t c = first; c <= last && c < _instResidency.chunkCount; ++c) {
        _instResidency.lastUse[c] = _instResidency.tick;
        if (_instResidency.slotOfChunk[c] >= 0) continue;
        _instUploadQueue.push_back(c);
    }
    _instResidency.queuedChunks = (uint32_t)_instUploadQueue.size();

    const auto t0 = std::chrono::high_resolution_clock::now();
    for (size_t qi = 0; qi < _instUploadQueue.size(); ++qi) {
        // Deferred mode keeps at most one staged job; it is copied by the
        // next call (flushDeferredUpload above).
        if (_deferUpload && _deferredUpload.active) break;
        const uint32_t c = _instUploadQueue[qi];
        if (_instResidency.slotOfChunk[c] >= 0) continue;
        if (_instResidency.maxLoadsPerFrame > 0 && _instResidency.loadsThisFrame >= _instResidency.maxLoadsPerFrame) {
            _instResidency.pendingChunks++;
            // estimate remaining bytes
            for (size_t rqi = qi; rqi < _instUploadQueue.size(); ++rqi) {
                const uint32_t rc = _instUploadQueue[rqi];
                if (_instResidency.slotOfChunk[rc] >= 0) continue;
                const size_t cnt = std::min<size_t>(cs, (size_t)_instSrcCount - (size_t)rc * cs);
                _instResidency.pendingBytes += cnt * sizeof(InstanceRecord);
            }
            break;
        }
        int slot = -1;
        for (uint32_t s = 0; s < _instResidency.slotCount; ++s) { if (_instResidency.chunkOfSlot[s] < 0) { slot = (int)s; break; } }
        if (slot < 0) {
            uint32_t victim = UINT32_MAX; uint64_t best = UINT64_MAX;
            for (uint32_t cc = 0; cc < _instResidency.chunkCount; ++cc) {
                if (_instResidency.slotOfChunk[cc] < 0) continue;
                if (_instResidency.lastUse[cc] == _instResidency.tick) continue; // pinned this frame
                if (_instResidency.lastUse[cc] < best) { best = _instResidency.lastUse[cc]; victim = cc; }
            }
            if (victim == UINT32_MAX) {
                _instResidency.pendingChunks++;
                const size_t cnt = std::min<size_t>(cs, (size_t)_instSrcCount - (size_t)c * cs);
                _instResidency.pendingBytes += cnt * sizeof(InstanceRecord);
                continue;
            }
            slot = _instResidency.slotOfChunk[victim];
            _instResidency.slotOfChunk[victim] = -1;
            _instResidency.chunkOfSlot[slot] = -1;
            ++_instResidency.evictions;
        }
        const size_t srcOffsetInstances = (size_t)c * cs;
        const size_t count = std::min<size_t>(cs, (size_t)_instSrcCount - srcOffsetInstances);
        const size_t dstBytesOffset = (size_t)slot * cs * sizeof(InstanceRecord);
        const size_t srcBytes = count * sizeof(InstanceRecord);

        const void* uploadSrc = static_cast<const void*>(_instSrc + srcOffsetInstances);

        // Deferred cross-frame copy (opt-in): stage into a free persistent PBO
        // now, record the job, and let the NEXT call issue the GL copy
        // (flushDeferredUpload) so it overlaps the work in between.
        if (_deferUpload)
        {
            const int pboSlot = _uploadPboSlot & 1;
            if (_uploadFence[pboSlot] != nullptr) break; // PBO still in flight
            _uploadPboSlot ^= 1;
            if (_uploadPbo[pboSlot] == 0) g->glGenBuffers(1, &_uploadPbo[pboSlot]);
            g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[pboSlot]);
            const bool canPersist =
                (_uploadPboPtr[pboSlot] != nullptr && _uploadPboBytes[pboSlot] >= srcBytes);
            if (canPersist)
            {
                std::memcpy(_uploadPboPtr[pboSlot], uploadSrc, srcBytes);
            }
            else
            {
                if (_uploadPboPtr[pboSlot]) { g->glUnmapBuffer(0x8F36u); _uploadPboPtr[pboSlot] = nullptr; _uploadPboBytes[pboSlot] = 0; }
                using BufferStorageProc = void(APIENTRY*)(unsigned int, long long, const void*, unsigned int);
                using MapRangeProc = void*(APIENTRY*)(unsigned int, long long, long long, unsigned int);
                static auto bufferStorage = reinterpret_cast<BufferStorageProc>(wglGetProcAddress("glBufferStorage"));
                static auto mapRange = reinterpret_cast<MapRangeProc>(wglGetProcAddress("glMapBufferRange"));
                bool mapped = false;
                if (bufferStorage && mapRange)
                {
                    g->glDeleteBuffers(1, &_uploadPbo[pboSlot]);
                    g->glGenBuffers(1, &_uploadPbo[pboSlot]);
                    g->glBindBuffer(0x8F36u, _uploadPbo[pboSlot]);
                    const unsigned int storageFlags = 0x0042u;
                    const unsigned int mapFlags = 0x00C2u;
                    bufferStorage(0x8F36u, (long long)srcBytes, uploadSrc, storageFlags | mapFlags);
                    void* ptr = mapRange(0x8F36u, 0, (long long)srcBytes, mapFlags);
                    if (ptr) { _uploadPboPtr[pboSlot] = ptr; _uploadPboBytes[pboSlot] = srcBytes; mapped = true; }
                }
                if (!mapped)
                    g->glBufferData(0x8F36u, srcBytes, uploadSrc, GL_STREAM_DRAW);
            }
            g->glBindBuffer(0x8F36u, 0);
            _instResidency.slotOfChunk[c] = slot;
            _instResidency.chunkOfSlot[slot] = static_cast<int32_t>(c);
            _deferredUpload = DeferredUpload{};
            _deferredUpload.active = true;
            _deferredUpload.chunk = c;
            _deferredUpload.pboSlot = pboSlot;
            _deferredUpload.dstBytes = static_cast<uint32_t>(dstBytesOffset);
            _deferredUpload.srcBytes = static_cast<uint32_t>(srcBytes);
            break;
        }

        // Double-PBO staging (persistent-mapped when available).
        const int pboSlot = _uploadPboSlot & 1;
        _uploadPboSlot ^= 1;
        if (_uploadPbo[pboSlot] == 0) g->glGenBuffers(1, &_uploadPbo[pboSlot]);
        g->glBindBuffer(0x8F36u /*GL_COPY_READ_BUFFER*/, _uploadPbo[pboSlot]);
        const bool canPersist = (_uploadPboPtr[pboSlot] != nullptr && _uploadPboBytes[pboSlot] >= srcBytes);
        if (canPersist) {
            std::memcpy(_uploadPboPtr[pboSlot], uploadSrc, srcBytes);
        } else {
            // (Re)allocate; try persistent map once per slot.
            if (_uploadPboPtr[pboSlot]) { g->glUnmapBuffer(0x8F36u); _uploadPboPtr[pboSlot] = nullptr; _uploadPboBytes[pboSlot] = 0; }
            // Try immutable persistent-mapped storage.
            using BufferStorageProc = void(APIENTRY*)(unsigned int, long long, const void*, unsigned int);
            using MapRangeProc = void*(APIENTRY*)(unsigned int, long long, long long, unsigned int);
            static auto bufferStorage = reinterpret_cast<BufferStorageProc>(wglGetProcAddress("glBufferStorage"));
            static auto mapRange = reinterpret_cast<MapRangeProc>(wglGetProcAddress("glMapBufferRange"));
            bool mapped = false;
            if (bufferStorage && mapRange) {
                // Need a fresh buffer name for BufferStorage (immutable). Delete old.
                g->glDeleteBuffers(1, &_uploadPbo[pboSlot]);
                g->glGenBuffers(1, &_uploadPbo[pboSlot]);
                g->glBindBuffer(0x8F36u, _uploadPbo[pboSlot]);
                const unsigned int storageFlags = 0x0042u; /*MAP_WRITE_BIT|MAP_PERSISTENT_BIT*/
                const unsigned int mapFlags = 0x00C2u; /*MAP_WRITE_BIT|MAP_PERSISTENT_BIT|MAP_COHERENT_BIT*/
                bufferStorage(0x8F36u, (long long)srcBytes, uploadSrc, storageFlags | mapFlags);
                void* ptr = mapRange(0x8F36u, 0, (long long)srcBytes, mapFlags);
                if (ptr) { _uploadPboPtr[pboSlot] = ptr; _uploadPboBytes[pboSlot] = srcBytes; mapped = true; }
            }
            if (!mapped) {
                g->glBufferData(0x8F36u, srcBytes, uploadSrc, GL_STREAM_DRAW);
            }
        }
        g->glBindBuffer(0x8F37u /*GL_COPY_WRITE_BUFFER*/, _buffers.instanceSsbo);
        using CopyBufProc = void(APIENTRY*)(unsigned int, unsigned int, long long, long long, long long);
        static auto copyBuf = reinterpret_cast<CopyBufProc>(wglGetProcAddress("glCopyBufferSubData"));
        if (copyBuf) copyBuf(0x8F36u, 0x8F37u, 0, (long long)dstBytesOffset, (long long)srcBytes);
        else g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, (GLintptr)dstBytesOffset, (GLsizeiptr)srcBytes, uploadSrc);
        g->glBindBuffer(0x8F36u, 0);
        g->glBindBuffer(0x8F37u, 0);

        _instResidency.slotOfChunk[c] = slot;
        _instResidency.chunkOfSlot[slot] = (int32_t)c;
        applyVisibleOverrides(g, c, slot);
        ++_instResidency.loads;
        ++_instResidency.loadsThisFrame;
        ++_instResidency.uploads;
        _instResidency.uploadBytes += srcBytes;
        ++loaded;
        changed = true;
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    _instResidency.frameUploadMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    _instResidency.lastUploadMs = _instResidency.frameUploadMs;

    if (changed) {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pageTableSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, _instResidency.slotOfChunk.size()*sizeof(int32_t), _instResidency.slotOfChunk.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        // Fence for async DMA completion tracking (non-blocking poll next call).
        const int fenceSlot = _uploadPboSlot & 1;
        if (!_uploadFence[fenceSlot] && fenceSync) _uploadFence[fenceSlot] = fenceSync(0x9117u /*GL_SYNC_GPU_COMMANDS_COMPLETE*/, 0);
        if (!_uploadFence[1 - fenceSlot] && fenceSync) _uploadFence[1 - fenceSlot] = fenceSync(0x9117u, 0);
    }
    return loaded;
}

// ---------------------------------------------------------------------------
// ProgressiveScheduler
// ---------------------------------------------------------------------------

ProgressiveScheduler::ProgressiveScheduler(const fvm::Model& model, size_t budget)
    : _model(model), _budget(budget)
{
    const fvm::Instance* instances = model.instanceData();
    const size_t count = model.instanceCount();
    if (!instances || count == 0) return;

    uint32_t maxTile = 0;
    for (size_t i = 0; i < count; ++i) maxTile = std::max(maxTile, instances[i].tileId);
    const size_t bucketCount = maxTile + 1;
    _tileActivation.assign(bucketCount, 0);
    _tileOrder.resize(bucketCount);
    _tileInstanceCount.assign(bucketCount, 0);
    _lastVisibleTime.assign(bucketCount, 0.0);
    _tileCenter.assign(bucketCount * 3, 0.0f);
    _tileHalf.assign(bucketCount * 3, 0.0f);
    for (uint32_t t = 0; t <= maxTile; ++t) _tileOrder[t] = t;
    // Precompute per-tile counts once: update() is then O(tiles) instead of O(N).
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t tile = instances[i].tileId;
        if (tile <= maxTile) ++_tileInstanceCount[tile];
    }

    // Bucket extents for eye-distance sorting. With a tile table the AABBs
    // come straight from the file; legacy index-bucket files derive a
    // per-bucket centroid from their instances (half-extent 0 - those
    // buckets span the whole scene, so exact extents buy nothing).
    float sceneDiag2 = 0.0f;
    if (model.tileCount() > 0 && model.tileData())
    {
        const fvm::TileRecord* tiles = model.tileData();
        const size_t records = std::min<size_t>(model.tileCount(), bucketCount);
        float lo[3] = {1e30f, 1e30f, 1e30f};
        float hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t t = 0; t < records; ++t)
        {
            for (int c = 0; c < 3; ++c)
            {
                _tileCenter[t * 3 + c] = 0.5f * (tiles[t].minAabb[c] + tiles[t].maxAabb[c]);
                _tileHalf[t * 3 + c] = 0.5f * (tiles[t].maxAabb[c] - tiles[t].minAabb[c]);
                lo[c] = std::min(lo[c], tiles[t].minAabb[c]);
                hi[c] = std::max(hi[c], tiles[t].maxAabb[c]);
            }
        }
        for (int c = 0; c < 3; ++c)
        {
            const float d = hi[c] - lo[c];
            sceneDiag2 += d * d;
        }
    }
    else
    {
        std::vector<double> sums(bucketCount * 3, 0.0);
        float lo[3] = {1e30f, 1e30f, 1e30f};
        float hi[3] = {-1e30f, -1e30f, -1e30f};
        for (size_t i = 0; i < count; ++i)
        {
            const uint32_t tile = instances[i].tileId;
            if (tile > maxTile) continue;
            for (int c = 0; c < 3; ++c)
            {
                sums[tile * 3 + c] += instances[i].t[c];
                lo[c] = std::min(lo[c], instances[i].t[c]);
                hi[c] = std::max(hi[c], instances[i].t[c]);
            }
        }
        for (size_t t = 0; t < bucketCount; ++t)
        {
            const double inv = _tileInstanceCount[t] > 0 ? 1.0 / _tileInstanceCount[t] : 0.0;
            for (int c = 0; c < 3; ++c)
                _tileCenter[t * 3 + c] = static_cast<float>(sums[t * 3 + c] * inv);
        }
        for (int c = 0; c < 3; ++c)
        {
            const float d = hi[c] - lo[c];
            sceneDiag2 += d * d;
        }
    }

    // Priority term A (NAVISWORKS_PIPELINE 4.1, P = f(D, A, V)): the tile
    // AABB half-diagonal. Combined with the clamped eye distance it
    // approximates the on-screen angular size that decides which tiles the
    // streaming budget lands on first. Legacy index-bucket files have no
    // half extents (0) and fall back to distance order in the comparator.
    _tileHalfDiag.assign(bucketCount, 0.0f);
    for (size_t t = 0; t < bucketCount; ++t)
    {
        const float hx = _tileHalf[t * 3 + 0];
        const float hy = _tileHalf[t * 3 + 1];
        const float hz = _tileHalf[t * 3 + 2];
        _tileHalfDiag[t] = std::sqrt(hx * hx + hy * hy + hz * hz);
    }
    _tilePriority.assign(bucketCount, 0.0f);
    _sortKeyA.assign(bucketCount, 0.0f);
    _sortKeyB.assign(bucketCount, 0.0f);

    // Per-tile render-cost estimate for cost-weighted budgeting (triangles).
    // Normalized to "instance-equivalent" units so default budgets keep meaning.
    _tileCost.assign(bucketCount, 0);
    _tileResidency.assign(bucketCount, 0); // Unloaded
    _tileDeferAge.assign(bucketCount, 0);
    _evictCooldown.assign(bucketCount, 0);
    _residentTiles = 0;
    _prefetchedTiles = 0;
    const uint32_t geomCount = static_cast<uint32_t>(model.geometryCount());
    double totalTris = 0.0;
    for (size_t i = 0; i < count; ++i)
    {
        const uint32_t tile = instances[i].tileId;
        if (tile > maxTile) continue;
        uint32_t tris = 1;
        // Material weight (texture pipeline): textured materials cost more
        // (sampling + bandwidth), a distinct flat material a little more.
        float matWeight = 1.0f;
        const uint32_t gid = instances[i].geometryId;
        if (gid < geomCount) {
            const auto gv = model.geometry(gid);
            const uint32_t tcount = gv.indexCount / 3u;
            tris = tcount > 1u ? tcount : 1u;
            const uint32_t mid = gv.materialId;
            if (mid < model.materialCount() && model.materialData()[mid].textureId != 0)
                matWeight = 2.0f;
            else if (mid > 0)
                matWeight = 1.25f;
        }
        _tileCost[tile] += static_cast<uint32_t>(static_cast<float>(tris) * matWeight);
        // The normalisation average stays unweighted so the material weight
        // actually shifts relative cost between tiles.
        totalTris += static_cast<double>(tris);
    }
    const double avgTris = (count > 0) ? (totalTris / static_cast<double>(count)) : 1.0;
    const double invAvg = (avgTris > 0.0) ? (1.0 / avgTris) : 1.0;
    for (size_t t = 0; t < bucketCount; ++t)
    {
        // Cost unit ~= one "average" instance worth of triangles.
        const uint32_t inst = _tileInstanceCount[t];
        const uint32_t triEquiv = static_cast<uint32_t>(std::max(1.0, static_cast<double>(_tileCost[t]) * invAvg));
        _tileCost[t] = std::max(inst, triEquiv); // never cheaper than instance count
    }
    _tileBaseCost = _tileCost;          // view-independent part
    _tileActivatedCost.assign(bucketCount, 0);
    _totalCost = 0;
    for (uint32_t c : _tileCost) _totalCost += c;
    _activeCost = 0;

    // Re-sort when the eye moves beyond 5% of the scene diagonal: below that
    // threshold the priority order barely changes and skipping the
    // O(T log T) sort keeps the per-frame cost flat.
    _resortRadiusSq = 0.05f * 0.05f * sceneDiag2;
    if (_resortRadiusSq <= 0.0f) _resortRadiusSq = 1e-6f;
}

void ProgressiveScheduler::setViewProjection(const float viewProj[16], int viewportWidth,
                                             int viewportHeight)
{
    if (!viewProj || viewportWidth <= 0 || viewportHeight <= 0)
    {
        _hasViewProj = false;
        _hasFrustum = false;
        return;
    }
    // The viewer calls this every frame. Only an actual change of matrix or
    // viewport may invalidate the priority order - otherwise a static camera
    // would re-sort ~10k tiles every frame for nothing.
    const bool unchanged = _hasViewProj && _viewportW == viewportWidth &&
                           _viewportH == viewportHeight &&
                           std::memcmp(_viewProj, viewProj, sizeof(float) * 16) == 0;
    std::memcpy(_viewProj, viewProj, sizeof(float) * 16);
    _viewportW = viewportWidth;
    _viewportH = viewportHeight;
    _hasViewProj = true;

    // Gribb-Hartmann planes from the row vectors of the column-major matrix.
    // Same 6-plane convention as tile_cull.comp.glsl, so "outside the
    // frustum" means exactly the same thing on the streaming side and on the
    // GPU cull side.
    const float* m = _viewProj;
    const float r0[4] = {m[0], m[4], m[8], m[12]};
    const float r1[4] = {m[1], m[5], m[9], m[13]};
    const float r2[4] = {m[2], m[6], m[10], m[14]};
    const float r3[4] = {m[3], m[7], m[11], m[15]};
    for (int p = 0; p < 6; ++p)
    {
        float* dst = &_frustum[p * 4];
        for (int c = 0; c < 4; ++c)
        {
            switch (p)
            {
            case 0: dst[c] = r3[c] + r0[c]; break; // left
            case 1: dst[c] = r3[c] - r0[c]; break; // right
            case 2: dst[c] = r3[c] + r1[c]; break; // bottom
            case 3: dst[c] = r3[c] - r1[c]; break; // top
            case 4: dst[c] = r3[c] + r2[c]; break; // near
            default: dst[c] = r3[c] - r2[c]; break; // far
            }
        }
        const float len = std::sqrt(dst[0] * dst[0] + dst[1] * dst[1] + dst[2] * dst[2]);
        if (len > 1e-9f)
        {
            dst[0] /= len;
            dst[1] /= len;
            dst[2] /= len;
            dst[3] /= len;
        }
    }
    _hasFrustum = true;
    // A different projection means the previous priority order describes a
    // different view; force a rebuild on the next update().
    if (!unchanged)
        _orderValid = false;
}

void ProgressiveScheduler::setTileIoPending(const std::vector<uint8_t>* pending)
{
    if (!pending || pending->empty())
    {
        _tileIoPending.clear();
        _hasTileIoPending = false;
        return;
    }
    _tileIoPending.assign(_tileActivation.size(), 0);
    const size_t n = std::min(_tileIoPending.size(), pending->size());
    for (size_t t = 0; t < n; ++t)
        _tileIoPending[t] = (*pending)[t] ? 1 : 0;
    _hasTileIoPending = true;
}

void ProgressiveScheduler::setTileOcclusionMask(const std::vector<uint8_t>* mask)
{
    if (!mask || mask->empty())
    {
        _tileOcclusionMask.clear();
        _hasOcclusionMask = false;
        return;
    }
    // Sized to the scheduler's bucket space (instance tileIds), not the
    // incoming mask: files can carry more tile records than referenced
    // buckets. Missing entries default to visible - a tile is only ever
    // deferred on positive occlusion evidence.
    const size_t tiles = _tileActivation.size();
    _tileOcclusionMask.assign(tiles, 1);
    const size_t n = std::min(tiles, mask->size());
    for (size_t t = 0; t < n; ++t)
        _tileOcclusionMask[t] = (*mask)[t] ? 1 : 0;
    _hasOcclusionMask = true;
}

const std::vector<uint8_t>& ProgressiveScheduler::update(const float eye[3])
{
    ++_frameIndex;
    _nowSeconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // Reactivation cooldowns armed by hard-cap evictions (see the reclaim
    // pass): a tile stays out for the configured number of updates. Skipped
    // entirely while no cooldown is pending (the common case).
    if (_evictCooldownPending > 0)
    {
        for (uint32_t& cd : _evictCooldown)
        {
            if (cd == 0) continue;
            if (--cd == 0) --_evictCooldownPending;
        }
    }
    // Tiles inside the frustum are "recently seen": the eviction pass must
    // never reclaim one that is on screen right now. The timestamps are only
    // consumed by the FVM_EVICT_DEBUG diagnostics (when over the cap the
    // eviction grace is 0 anyway), so the O(T) loop runs only with the debug
    // flag instead of every frame.
    static const bool evictDebug = std::getenv("FVM_EVICT_DEBUG") != nullptr;
    if (evictDebug && _hasViewProj)
    {
        const size_t tiles = _tilePriority.size();
        for (size_t t = 0; t < tiles; ++t)
            if (_tilePriority[t] > 0.0f)
                _lastVisibleTime[t] = _nowSeconds;
    }
    const float dx = eye[0] - _lastEye[0];
    const float dy = eye[1] - _lastEye[1];
    const float dz = eye[2] - _lastEye[2];
    const bool eyeMoved = dx * dx + dy * dy + dz * dz > _resortRadiusSq;
    // Throttle: continuous motion exceeds the radius threshold every frame;
    // re-sorting at most every _resortMinFrames updates keeps the O(T log T)
    // cost bounded without starving the order (the eye delta accumulates
    // until the next allowed sort).
    const bool resortThrottled = _orderValid &&
        (_frameIndex - _lastResortFrame) < _resortMinFrames;
    if (!_orderValid || (eyeMoved && !resortThrottled))
    {
        if (evictDebug && (_frameIndex % 60) == 0)
            std::printf("[resort] frame=%llu tiles=%zu\n",
                        (unsigned long long)_frameIndex, _tileOrder.size());
        _lastEye[0] = eye[0];
        _lastEye[1] = eye[1];
        _lastEye[2] = eye[2];

        // NAVISWORKS_PIPELINE 4.1: P = f(D, A, V), and objects completely
        // outside the frustum are culled outright. V is the AABB-vs-frustum
        // p-vertex test (identical to the GPU tile pass); A is the projected
        // AABB area in pixels, because that is what the user actually sees -
        // a nearby tile that covers 20 px must not outrank a large wall.
        // Tiles that fail V get priority 0: they never consume the frame
        // budget while navigating, only during the idle backfill.
        //
        // Corners on the wrong side of w = 0 are behind the eye: if all eight
        // are, the tile cannot be seen; if only some are, the camera straddles
        // it and it must load first, hence the deliberately huge area.
        if (_hasViewProj)
        {
            const float* m = _viewProj;
            const float halfW = 0.5f * static_cast<float>(_viewportW);
            const float halfH = 0.5f * static_cast<float>(_viewportH);
            const size_t tiles = _tileCenter.size() / 3;
            for (size_t t = 0; t < tiles; ++t)
            {
                // V: AABB vs frustum, p-vertex (furthest corner along the
                // plane normal); if it is outside any plane the box is out.
                bool visible = true;
                if (_hasFrustum)
                {
                    for (int p = 0; p < 6 && visible; ++p)
                    {
                        const float* pl = &_frustum[p * 4];
                        const float x = _tileCenter[t * 3 + 0] +
                                        (pl[0] >= 0.0f ? _tileHalf[t * 3 + 0] : -_tileHalf[t * 3 + 0]);
                        const float y = _tileCenter[t * 3 + 1] +
                                        (pl[1] >= 0.0f ? _tileHalf[t * 3 + 1] : -_tileHalf[t * 3 + 1]);
                        const float z = _tileCenter[t * 3 + 2] +
                                        (pl[2] >= 0.0f ? _tileHalf[t * 3 + 2] : -_tileHalf[t * 3 + 2]);
                        if (pl[0] * x + pl[1] * y + pl[2] * z + pl[3] < 0.0f)
                            visible = false;
                    }
                }
                if (!visible)
                {
                    _tilePriority[t] = 0.0f;
                    continue;
                }

                // A: projected AABB area in pixels (approx). Clamp behind corners to
                // a small positive w to reduce the "all-behind => huge" artifacts
                // when the camera is very near a tile face (P/A refinement, step 1).
                float minX = 1e30f, minY = 1e30f, maxX = -1e30f, maxY = -1e30f;
                int behind = 0;
                for (int corner = 0; corner < 8; ++corner)
                {
                    const float x = _tileCenter[t * 3 + 0] +
                                    ((corner & 1) ? _tileHalf[t * 3 + 0] : -_tileHalf[t * 3 + 0]);
                    const float y = _tileCenter[t * 3 + 1] +
                                    ((corner & 2) ? _tileHalf[t * 3 + 1] : -_tileHalf[t * 3 + 1]);
                    const float z = _tileCenter[t * 3 + 2] +
                                    ((corner & 4) ? _tileHalf[t * 3 + 2] : -_tileHalf[t * 3 + 2]);
                    const float cx = m[0] * x + m[4] * y + m[8] * z + m[12];
                    const float cy = m[1] * x + m[5] * y + m[9] * z + m[13];
                    float cw = m[3] * x + m[7] * y + m[11] * z + m[15];
                    if (cw <= 1e-5f)
                    {
                        ++behind;
                        // Use a small epsilon to keep a finite projection for
                        // partially-behind tiles instead of forcing a huge priority.
                        cw = 1e-5f;
                    }
                    float px = (cx / cw) * halfW;
                    float py = (cy / cw) * halfH;
                    // Clamp to a slightly expanded viewport to approximate visible
                    // screen contribution without letting far-off projections explode.
                    const float padX = halfW * 1.2f;
                    const float padY = halfH * 1.2f;
                    px = std::max(-padX, std::min(padX, px));
                    py = std::max(-padY, std::min(padY, py));
                    minX = std::min(minX, px);
                    maxX = std::max(maxX, px);
                    minY = std::min(minY, py);
                    maxY = std::max(maxY, py);
                }
                if (behind == 8)
                    _tilePriority[t] = 0.0f;
                else
                    _tilePriority[t] = std::max((maxX - minX) * (maxY - minY), 1e-3f);
            }
        }

        // Precompute the sort keys once: O(T) heavy math, then every one of
        // the O(T log T) comparisons is two array reads. Ordering matches the
        // old per-comparison version: projected area desc, then angular size
        // (halfDiag^2 / distance^2) desc, then nearest, then tile id.
        const size_t keyTiles = _tileCenter.size() / 3;
        for (size_t t = 0; t < keyTiles; ++t)
        {
            _sortKeyA[t] = _hasViewProj ? _tilePriority[t] : 0.0f;
            float d2 = 0.0f;
            for (int c = 0; c < 3; ++c)
            {
                const float v = std::max(std::fabs(eye[c] - _tileCenter[t * 3 + c]) - _tileHalf[t * 3 + c], 0.0f);
                d2 += v * v;
            }
            const float h = _tileHalfDiag[t];
            // h>0: angular-size key; h==0 (legacy buckets): -distance^2 so a
            // plain descending sort keeps the nearest first.
            _sortKeyB[t] = h > 0.0f ? (h * h) / (d2 + 1e-6f) : -d2;
        }
        std::sort(_tileOrder.begin(), _tileOrder.end(), [this](uint32_t a, uint32_t b) {
            const float pa = _sortKeyA[a];
            const float pb = _sortKeyA[b];
            if (pa != pb) return pa > pb;
            const float sa = _sortKeyB[a];
            const float sb = _sortKeyB[b];
            if (sa != sb) return sa > sb;
            return a < b;
        });
        _orderValid = true;
        _lastResortFrame = _frameIndex;

        // Cost re-weighting (cost-weighted mode only): GPU cost of a tile is
        // vertex work (the view-independent base) plus fragment work roughly
        // proportional to its projected pixel area. alpha calibrates the area
        // term so both terms are equal in aggregate - no arbitrary constant,
        // and totalCost stays in the same order of magnitude as before.
        if (_costWeightedBudget && _tileBaseCost.size() == _tileCost.size() &&
            _tileActivatedCost.size() == _tileCost.size())
        {
            double sumBase = 0.0, sumArea = 0.0;
            for (size_t t = 0; t < _tileBaseCost.size(); ++t)
            {
                sumBase += _tileBaseCost[t];
                sumArea += std::max(_tilePriority[t], 0.0f);
            }
            const double alpha = sumArea > 0.0 ? sumBase / sumArea : 0.0;
            _totalCost = 0;
            for (size_t t = 0; t < _tileCost.size(); ++t)
            {
                const double area = std::max(_tilePriority[t], 0.0f);
                _tileCost[t] = _tileBaseCost[t] +
                               static_cast<uint32_t>(alpha * area);
                _totalCost += _tileCost[t];
            }
        }
    }

    // Priority traversal, restarted from the top of the order every frame -
    // exactly NAVISWORKS_PIPELINE 4.1: walk in priority order and stop when
    // the frame budget is exhausted. A saved cursor is wrong here: after a
    // re-sort the highest-priority tiles are at the front again, so a cursor
    // left behind them would starve the region the user just turned to (the
    // "move the view there and it stays empty" bug). Re-walking is cheap -
    // active tiles are a boolean test, and the budget counts only new
    // instances.
    //
    // While navigating (_backfill == false) the walk stops at the first
    // frustum-rejected tile: off-screen geometry is culled outright instead
    // of competing for the budget. Once the camera is idle, the same walk
    // continues through them and backfills the model.
    //
    // Occlusion-informed ordering (PARITY_ROADMAP 8.2 P0, round 26): with a
    // hint present the budget is spent in TWO ordered passes over the same
    // priority order - pass 1 activates tiles the Hi-Z mask reports visible,
    // pass 2 takes the masked-out rest. The mask REORDERS, it never drops:
    // every tile is still visited, so backfill always completes the whole
    // model. Hard-gating candidates on the mask instead is the documented
    // starvation anti-pattern - occlusion masks flip abruptly from frame to
    // frame, and dropping candidates on them starves whatever region the
    // user turns to next (Cesium semantics: stop refinement, not cull).
    // Without a hint the walk is the original single pass, unchanged.
    size_t activated = 0;
    size_t activatedCost = 0;
    bool capReached = false;
    const int passes = _hasOcclusionMask ? 2 : 1;
    // Once every instance is active there is nothing to activate: skip the
    // O(T) walk entirely (the steady state of a fully streamed model).
    for (int pass = 0; pass < passes && _activeInstances < _model.instanceCount(); ++pass)
    {
        for (size_t i = 0; i < _tileOrder.size() && activatedCost < _budget; ++i)
        {
            const uint32_t tile = _tileOrder[i];
            if (_tileActivation[tile]) continue;
            // Recently evicted under the hard cap: hold it out until the
            // cooldown expires instead of immediately re-activating it.
            if (tile < _evictCooldown.size() && _evictCooldown[tile] > 0) continue;
            // Strict cap: at the cap no new tile may join; eviction frees
            // room when the priority walk would otherwise keep growing.
            if (_hardMaxActive && _maxActive > 0 && _activeInstances >= _maxActive)
                break;
            // 2-phase HZB scheduling: masked-out tiles are deferred (candidate set),
            // not dropped. When a fresh pyramid marks them visible they are
            // naturally picked in pass 1 on the next update() = candidate rescue.
            // With rescue enabled, a tile deferred for too long is promoted to
            // pass 1 even if the (possibly stale) mask still says occluded.
            const bool rescued = _occlusionRescueFrames > 0 &&
                                 tile < _tileDeferAge.size() &&
                                 _tileDeferAge[tile] >= _occlusionRescueFrames;
            const bool maskedOut = _hasOcclusionMask && _tileOcclusionMask[tile] == 0 && !rescued;
            if (pass == 0 ? maskedOut : !maskedOut) continue;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f)
                break;
            // Working-set cap: once the cap is reached, only on-screen tiles may
            // still consume budget. Off-screen tiles would be evicted again in
            // the same update, so loading them would be pure churn.
            if (_maxActive > 0 && _activeInstances >= _maxActive &&
                (!_hasViewProj || _tilePriority[tile] <= 0.0f))
                continue;
            const uint32_t inst = _tileInstanceCount[tile];
            uint32_t cost = (_costWeightedBudget && tile < _tileCost.size() && _tileCost[tile] > 0)
                ? _tileCost[tile] : inst;
            // IO term: the tile's instance chunks are not resident, so this
            // activation will compete for the shared upload budget. Charge a
            // 50% penalty so resident tiles win ties under a capped pool.
            if (_hasTileIoPending && tile < _tileIoPending.size() && _tileIoPending[tile])
                cost += std::max(cost / 2u, 1u);
            // Sustained active-set cap: never let the working set exceed the
            // GPU budget that keeps the target frame rate. The priority walk
            // stops here (later tiles are less important), so the scene stays
            // progressive instead of over-activating and dropping below 60fps.
            if (_activeCostCap > 0 && _activeCost + cost > _activeCostCap)
            {
                capReached = true;
                break;
            }
            _tileActivation[tile] = 1;
            if (tile < _tileActivatedCost.size()) _tileActivatedCost[tile] = cost;
            activated += inst;
            activatedCost += cost;
            _activeCost += cost;
            _activeInstances += inst;
            ++_activeTiles;
            if (tile < _tileResidency.size()) { if (_tileResidency[tile] == 1 && _prefetchedTiles > 0) --_prefetchedTiles; _tileResidency[tile] = 2; ++_residentTiles; }
        }
        if (capReached || activatedCost >= _budget) break;
    }

    // Defer-age bookkeeping for occlusion rescue: inactive tiles the mask
    // still reports occluded age by one update; anything activated or
    // reported visible resets. Ages saturate at the rescue threshold so a
    // promoted tile stays promoted until the mask changes or it activates.
    if (_hasOcclusionMask && _occlusionRescueFrames > 0 && !_tileDeferAge.empty())
    {
        const uint32_t saturation = _occlusionRescueFrames;
        const size_t tiles = std::min(_tileDeferAge.size(), _tileOcclusionMask.size());
        for (size_t t = 0; t < tiles; ++t)
        {
            if (!_tileActivation[t] && _tileOcclusionMask[t] == 0)
                _tileDeferAge[t] = std::min(_tileDeferAge[t] + 1, saturation);
            else
                _tileDeferAge[t] = 0;
        }
    }

#ifdef _WIN32
    // Predictive IO (out-of-core assist): prefetch upcoming inactive tile
    // instance ranges into RAM so the next activation doesn't page-fault on the
    // mmap. Best-effort, bounded (small fixed window).
    // Throttled: PrefetchVirtualMemory is a syscall and the touched pages stay
    // resident, so re-issuing every update only burns CPU. Skip once complete.
    if (_model.instanceData() && _model.tileData() &&
        _activeInstances < _model.instanceCount() && _prefetchCountdown == 0)
    {
        _prefetchCountdown = 4;
        WIN32_MEMORY_RANGE_ENTRY entries[8];
        uint32_t ids[8] = {};
        ULONG n = 0;
        for (size_t i = 0; i < _tileOrder.size() && n < 8; ++i)
        {
            const uint32_t tile = _tileOrder[i];
            if (_tileActivation[tile]) continue;
            if (_hasViewProj && !_backfill && _tilePriority[tile] <= 0.0f) break;
            const auto* rec = _model.tileData() + tile;
            if (rec->instanceCount == 0) continue;
            entries[n].VirtualAddress = const_cast<fvm::Instance*>(_model.instanceData() + rec->instanceOffset);
            entries[n].NumberOfBytes = static_cast<SIZE_T>(rec->instanceCount) * sizeof(fvm::Instance);
            ids[n] = tile;
            if (tile < _tileResidency.size() && _tileResidency[tile] == 0) { _tileResidency[tile] = 1; ++_prefetchedTiles; }
            ++n;
        }
        // Failure fallback: the Prefetched marks were optimistic; if the
        // syscall fails, roll them back so the residency state machine never
        // claims pages that were not warmed (FVM_PREFETCH_FAIL_TEST forces the
        // failure path for verification).
        static const bool prefetchFailTest = std::getenv("FVM_PREFETCH_FAIL_TEST") != nullptr;
        if (n > 0 && (prefetchFailTest ||
                      !PrefetchVirtualMemory(GetCurrentProcess(), n, entries, 0)))
        {
            for (ULONG k = 0; k < n; ++k)
            {
                const uint32_t tile = ids[k];
                if (tile < _tileResidency.size() && _tileResidency[tile] == 1)
                {
                    _tileResidency[tile] = 0;
                    if (_prefetchedTiles > 0) --_prefetchedTiles;
                }
            }
        }
    }
    else if (_prefetchCountdown > 0)
    {
        --_prefetchCountdown;
    }
#endif

    // Telemetry for the deferred backlog: inactive tiles currently carrying
    // mask==0. Cheap O(T) walk; zero when no hint is set. Near a wall with
    // the camera idle this is the count of tiles behind the wall that the
    // second pass has not streamed in yet.
    _occludedDeferred = 0;
    if (_hasOcclusionMask)
    {
        const size_t tiles = _tileOcclusionMask.size();
        for (size_t t = 0; t < tiles; ++t)
            if (!_tileActivation[t] && _tileOcclusionMask[t] == 0)
                ++_occludedDeferred;
    }
    // 2-phase HZB candidates: same deferred set (stale-HZB rejects) that will be
    // rescued automatically when the refreshed mask marks them visible.
    _occlusionCandidates = _occludedDeferred;

    // IO-pending backlog: inactive tiles whose instance chunks are not
    // resident (activation would upload). Telemetry for the IO cost term.
    _ioPendingTiles = 0;
    if (_hasTileIoPending)
    {
        const size_t tiles = std::min(_tileIoPending.size(), _tileActivation.size());
        for (size_t t = 0; t < tiles; ++t)
            if (!_tileActivation[t] && _tileIoPending[t]) ++_ioPendingTiles;
    }

    // Reclaim: bound the working set by deactivating tiles that are off
    // screen and have been for a while. Visible tiles never leave, so the
    // image cannot change; when the camera returns, they stream back in
    // through the normal priority walk. This is what keeps a long orbit over
    // a 10M model from activating every tile it flies past.
    _evictedLastUpdate = 0;
    const bool overCostCap = (_activeCostCap > 0 && _activeCost > _activeCostCap);
    const bool overCap = (_maxActive > 0 && _activeInstances > _maxActive) || overCostCap;
    // Hard-cap mode (or any over-cap situation): drop grace to 0 so the cap is
    // actually enforced under motion (otherwise orbit keeps tiles "recent" and
    // nothing is evictable). On-screen tiles remain protected to avoid popping.
    const double graceSeconds = (_hardMaxActive || overCap) ? 0.0 : 3.0;
    const size_t maxEvictionsPerUpdate = (_hardMaxActive || overCap) ? 8192 : 1024;
    if (evictDebug && (_frameIndex % 60) == 0)
    {
        size_t off = 0, cand = 0;
        for (size_t t = 0; t < _tileActivation.size(); ++t)
        {
            if (!_tileActivation[t]) continue;
            if (_tilePriority[t] <= 0.0f)
            {
                ++off;
                if (_nowSeconds - _lastVisibleTime[t] > graceSeconds) ++cand;
            }
        }
        std::printf("[evict] frame=%llu active=%zu max=%zu viewproj=%d off=%zu cand=%zu hard=%d grace=%.1f\n",
                    (unsigned long long)_frameIndex, _activeInstances, _maxActive,
                    _hasViewProj ? 1 : 0, off, cand, _hardMaxActive ? 1 : 0, graceSeconds);
    }
    if (_hasViewProj && overCap)
    {
        for (size_t t = 0;
             t < _tileActivation.size() &&
             ((_maxActive > 0 && _activeInstances > _maxActive) ||
              (_activeCostCap > 0 && _activeCost > _activeCostCap)) &&
             _evictedLastUpdate < maxEvictionsPerUpdate;
             ++t)
        {
            if (!_tileActivation[t]) continue;
            if (_tilePriority[t] > 0.0f) continue;                // on screen
            if (_nowSeconds - _lastVisibleTime[t] <= graceSeconds) continue;
            _tileActivation[t] = 0;
            _activeInstances -= _tileInstanceCount[t];
            // Subtract the cost recorded at activation: a re-sort may have
            // re-weighted _tileCost since then.
            const uint32_t evictCost =
                (t < _tileActivatedCost.size() && _tileActivatedCost[t] > 0)
                    ? _tileActivatedCost[t]
                    : ((_costWeightedBudget && t < _tileCost.size()) ? _tileCost[t]
                                                                    : _tileInstanceCount[t]);
            if (t < _tileActivatedCost.size()) _tileActivatedCost[t] = 0;
            _activeCost = (_activeCost > evictCost) ? (_activeCost - evictCost) : 0;
            --_activeTiles;
            if (t < _tileResidency.size() && _tileResidency[t] == 2 && _residentTiles > 0) --_residentTiles;
            if (t < _tileResidency.size()) _tileResidency[t] = 3; // Evictable
            ++_evictedLastUpdate;
            ++_evictedTotal;
        }
        // Hard cap: if evicting every off-screen tile was not enough, drop the
        // lowest-priority on-screen tiles too (controlled pop, tail of the
        // priority order first). Each eviction arms a reactivation cooldown so
        // the strict cap cannot degenerate into per-frame evict/activate churn.
        if (_hardMaxActive && _maxActive > 0 &&
            _evictCooldown.size() == _tileActivation.size())
        {
            for (size_t k = _tileOrder.size();
                 k-- > 0 && _evictedLastUpdate < maxEvictionsPerUpdate;)
            {
                if (_activeInstances <= _maxActive &&
                    !(_activeCostCap > 0 && _activeCost > _activeCostCap))
                    break;
                const uint32_t t = _tileOrder[k];
                if (!_tileActivation[t]) continue;
                if (_evictCooldown[t] > 0) continue;
                _tileActivation[t] = 0;
                _activeInstances -= _tileInstanceCount[t];
                const uint32_t evictCost =
                    (t < _tileActivatedCost.size() && _tileActivatedCost[t] > 0)
                        ? _tileActivatedCost[t]
                        : ((_costWeightedBudget && t < _tileCost.size()) ? _tileCost[t]
                                                                        : _tileInstanceCount[t]);
                if (t < _tileActivatedCost.size()) _tileActivatedCost[t] = 0;
                _activeCost = (_activeCost > evictCost) ? (_activeCost - evictCost) : 0;
                --_activeTiles;
                if (t < _tileResidency.size() && _tileResidency[t] == 2 && _residentTiles > 0) --_residentTiles;
                if (t < _tileResidency.size()) _tileResidency[t] = 3; // Evictable
                if (_evictCooldownFrames > 0)
                {
                    if (_evictCooldown[t] == 0) ++_evictCooldownPending;
                    _evictCooldown[t] = _evictCooldownFrames;
                }
                ++_evictedLastUpdate;
                ++_evictedTotal;
            }
        }
        // Recompute resident count defensively (cheap O(T) only when over cap).
        _residentTiles = 0; _prefetchedTiles = 0;
        for (size_t t = 0; t < _tileResidency.size(); ++t) {
            if (_tileActivation[t]) { _tileResidency[t] = 2; ++_residentTiles; }
            else if (_tileResidency[t] == 1) ++_prefetchedTiles;
            else if (_tileResidency[t] != 3) _tileResidency[t] = 0;
        }
    }

    // Residency state machine diagnostics (FVM_RESIDENCY_DEBUG=1): recount
    // from the state array and print tracked vs actual. Drift means a
    // transition updated the state without its counter (or vice versa).
    static const bool residencyDebug = std::getenv("FVM_RESIDENCY_DEBUG") != nullptr;
    if (residencyDebug && (_frameIndex % 60) == 0)
    {
        size_t un = 0, pre = 0, res = 0, ev = 0;
        for (uint8_t st : _tileResidency)
        {
            switch (st)
            {
            case 1: ++pre; break;
            case 2: ++res; break;
            case 3: ++ev; break;
            default: ++un; break;
            }
        }
        std::printf("[residency] frame=%llu tiles=%zu unloaded=%zu prefetched=%zu/%zu resident=%zu/%zu evictable=%zu\n",
                    (unsigned long long)_frameIndex, _tileResidency.size(), un,
                    _prefetchedTiles, pre, _residentTiles, res, ev);
    }
    return _tileActivation;
}

void Pipeline::updateGeometryGpuRecord(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRecordsCpu.size()) return;
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.geometrySsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       static_cast<GLintptr>(geomIndex * sizeof(GeometryRecord)),
                       sizeof(GeometryRecord), &_geomRecordsCpu[geomIndex]);
    const DrawElementsIndirectCommand& cmd = _geomCommandsCpu[geomIndex];
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[s]);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           static_cast<GLintptr>(geomIndex * sizeof(DrawElementsIndirectCommand)),
                           sizeof(DrawElementsIndirectCommand), &cmd);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pickCommandSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       static_cast<GLintptr>(geomIndex * sizeof(DrawElementsIndirectCommand)),
                       sizeof(DrawElementsIndirectCommand), &cmd);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

void Pipeline::uploadGeometryData(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return;
    const fvm::GeometryView geom = _model.geometry(geomIndex);
    GeomResidency& r = _geomRes[geomIndex];
    const size_t posOff = static_cast<size_t>(geom.positions - _model.positionsBase()) * sizeof(int16_t);
    const size_t posBytes = geom.positionCount * 3 * sizeof(int16_t);
    const size_t normOff = static_cast<size_t>(geom.normals - _model.normalsBase()) * sizeof(int8_t);
    const size_t normBytes = geom.normalCount * 2 * sizeof(int8_t);
    const size_t idxOff = static_cast<size_t>(geom.indices - _model.indicesBase()) * sizeof(uint32_t);
    const size_t idxBytes = geom.indexCount * sizeof(uint32_t);

    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.positionVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)posOff, (GLsizeiptr)posBytes, geom.positions);
    g->glBindBuffer(GL_ARRAY_BUFFER, _buffers.normalVbo);
    g->glBufferSubData(GL_ARRAY_BUFFER, (GLintptr)normOff, (GLsizeiptr)normBytes, geom.normals);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, _buffers.ebo);
    g->glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, (GLintptr)idxOff, (GLsizeiptr)idxBytes, geom.indices);

    r.posBytes = posBytes; r.normBytes = normBytes; r.idxBytes = idxBytes;
    r.baseVertex = static_cast<uint32_t>(geom.positions - _model.positionsBase()) / 3;
    r.firstIndex = static_cast<uint32_t>(geom.indices - _model.indicesBase());
    r.totalBytes = posBytes + normBytes + idxBytes;
    g->glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
}

void Pipeline::evictGeometry(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return;
    GeomResidency& r = _geomRes[geomIndex];
    if (!r.resident) return;
    r.resident = false;
    _geomResidentBytes = (_geomResidentBytes > r.totalBytes) ? (_geomResidentBytes - r.totalBytes) : 0;
    ++_residency.evictedGeometries;

    DrawElementsIndirectCommand zeroCmd{};
    zeroCmd.baseInstance = static_cast<uint32_t>(geomIndex);
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.commandSsbo[s]);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                           (GLintptr)(geomIndex * sizeof(DrawElementsIndirectCommand)),
                           sizeof(DrawElementsIndirectCommand), &zeroCmd);
    }
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.pickCommandSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                       (GLintptr)(geomIndex * sizeof(DrawElementsIndirectCommand)),
                       sizeof(DrawElementsIndirectCommand), &zeroCmd);
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

bool Pipeline::ensureGeometryResident(osg::GLExtensions* g, size_t geomIndex)
{
    if (geomIndex >= _geomRes.size()) return false;
    GeomResidency& r = _geomRes[geomIndex];
    r.lastUse = _residencyFrame;
    if (r.resident) return true;

    const fvm::GeometryView geom = _model.geometry(geomIndex);
    const size_t total = geom.positionCount * 3 * sizeof(int16_t)
                       + geom.normalCount * 2 * sizeof(int8_t)
                       + geom.indexCount * sizeof(uint32_t);
    if (_geomResidencyBudgetBytes > 0)
    {
        while (_geomResidentBytes + total > _geomResidencyBudgetBytes)
        {
            size_t victim = static_cast<size_t>(-1);
            uint64_t best = UINT64_MAX;
            for (size_t i = 0; i < _geomRes.size(); ++i)
            {
                if (!_geomRes[i].resident) continue;
                if (_geomNeeded.size() == _geomRes.size() && _geomNeeded[i]) continue;
                if (_geomRes[i].lastUse < best) { best = _geomRes[i].lastUse; victim = i; }
            }
            if (victim == static_cast<size_t>(-1) || victim == geomIndex) break;
            evictGeometry(g, victim);
        }
    }

    uploadGeometryData(g, geomIndex);
    r.resident = true;
    r.lastUse = _residencyFrame;
    _geomResidentBytes += r.totalBytes;
    ++_residency.geometryUploads;

    if (geomIndex < _geomCommandsCpu.size())
    {
        _geomCommandsCpu[geomIndex].count = static_cast<uint32_t>(geom.indexCount);
        _geomCommandsCpu[geomIndex].instanceCount = 0;
        _geomCommandsCpu[geomIndex].firstIndex = static_cast<uint32_t>(geom.indices - _model.indicesBase());
        _geomCommandsCpu[geomIndex].baseVertex = static_cast<uint32_t>(geom.positions - _model.positionsBase()) / 3;
        _geomCommandsCpu[geomIndex].baseInstance = static_cast<uint32_t>(geomIndex);
    }
    updateGeometryGpuRecord(g, geomIndex);
    return true;
}

void Pipeline::ensureResidency(osg::GLExtensions* g, const std::vector<uint8_t>& tileActivation)
{
    if (!_residencyInitialized) return;
    ++_residencyFrame;
    const size_t tileCount = _tileRes.size();
    const size_t geomCount = _geomRes.size();
    if (_geomNeeded.size() != geomCount) _geomNeeded.assign(geomCount, 0);
    std::fill(_geomNeeded.begin(), _geomNeeded.end(), 0);

    if (_model.tileCount() == 0)
    {
        for (size_t gi = 0; gi < geomCount; ++gi) ensureGeometryResident(g, gi);
        _residency.residentGeometries = 0;
        _residency.residentGeometryBytes = _geomResidentBytes;
        for (size_t i = 0; i < geomCount; ++i) if (_geomRes[i].resident) ++_residency.residentGeometries;
        return;
    }

    for (size_t t = 0; t < tileCount && t < tileActivation.size(); ++t)
    {
        const bool active = tileActivation[t] != 0;
        TileResidency& tr = _tileRes[t];
        if (active)
        {
            tr.lastUse = _residencyFrame;
            if (!tr.resident)
            {
                if (t < _model.tileCount())
                {
                    const fvm::TileRecord& rec = _model.tileData()[t];
                    const size_t ioff = rec.instanceOffset;
                    const size_t icnt = rec.instanceCount;
                    if (icnt > 0 && _model.instanceData())
                    {
                        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.instanceSsbo);
                        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                           (GLintptr)(ioff * sizeof(fvm::Instance)),
                                           (GLsizeiptr)(icnt * sizeof(fvm::Instance)),
                                           _model.instanceData() + ioff);
                        if (_buffers.hasColors && _model.colorData())
                        {
                            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.colorSsbo);
                            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                                               (GLintptr)(ioff * sizeof(uint32_t)),
                                               (GLsizeiptr)(icnt * sizeof(uint32_t)),
                                               _model.colorData() + ioff);
                        }
                        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
                    }
                }
                tr.resident = true;
                ++_residency.tileUploads;
                ++_residency.residentTiles;
            }
            if (t < _tileGeomRefs.size())
                for (uint32_t gid : _tileGeomRefs[t])
                    if (gid < geomCount) _geomNeeded[gid] = 1;
        }
        else if (tr.resident)
        {
            tr.resident = false;
            if (_residency.residentTiles > 0) --_residency.residentTiles;
            ++_residency.evictedTiles;
        }
    }

    for (size_t gi = 0; gi < geomCount; ++gi)
        if (_geomNeeded[gi]) ensureGeometryResident(g, gi);

    _residency.residentGeometries = 0;
    _residency.residentGeometryBytes = _geomResidentBytes;
    for (size_t i = 0; i < geomCount; ++i) if (_geomRes[i].resident) ++_residency.residentGeometries;

}

void Pipeline::ensureFrameResidency(osg::GLExtensions* g,
                                      const std::vector<uint8_t>& tileActivation,
                                      const float cameraPos[3])
{
    // Virtualized instance residency: ensure active-tile chunks are resident (LRU reload).
    if (_instSrc && _instResidency.chunkCount > 0) {
        ++_instResidency.tick;
        _instResidency.loadsThisFrame = 0;
        _texScanItems = 0;
        if (_tileSrc && _tileSrcCount > 0) {
            std::vector<uint32_t> activeTiles;
            activeTiles.reserve(tileActivation.size());
            for (size_t t = 0; t < tileActivation.size() && t < _tileSrcCount; ++t)
                if (tileActivation[t]) activeTiles.push_back((uint32_t)t);
            // Priority: the scheduler's screen priority when provided (it
            // already encodes frustum visibility and projected area), then
            // visible(active+HiZ visible), then nearer distance.
            {
                FVM_SCOPED_TIMER("inst_sort");
                static const bool legacyInstSort =
                    std::getenv("FVM_LEGACY_INST_SORT") != nullptr;
                if (legacyInstSort)
                {
                    std::sort(activeTiles.begin(), activeTiles.end(), [&](uint32_t a, uint32_t b){
                        if (_tileLoadPriority.size() >= _tileSrcCount) {
                            const float pa = _tileLoadPriority[a], pb = _tileLoadPriority[b];
                            if (pa != pb) return pa > pb;
                        }
                        auto visible = [&](uint32_t t)->int {
                            if (_lastTileVisibleMask.size() == _tileSrcCount) return _lastTileVisibleMask[t] ? 0 : 1;
                            return 1;
                        };
                        auto d2 = [&](uint32_t t){
                            const auto& tr = _tileSrc[t];
                            const float cx=(tr.minAabb[0]+tr.maxAabb[0])*0.5f, cy=(tr.minAabb[1]+tr.maxAabb[1])*0.5f, cz=(tr.minAabb[2]+tr.maxAabb[2])*0.5f;
                            const float dx=cx-cameraPos[0], dy=cy-cameraPos[1], dz=cz-cameraPos[2];
                            return dx*dx+dy*dy+dz*dz;
                        };
                        const int va=visible(a), vb=visible(b);
                        if (va != vb) return va < vb;
                        return d2(a) < d2(b);
                    });
                }
                else
                {
                    // Precompute the keys once: the comparator then compares
                    // plain fields instead of recomputing distance/visibility
                    // on every one of the O(T log T) comparisons.
                    struct TileKey { float prio; int32_t visible; float d2; uint32_t tile; };
                    std::vector<TileKey> keys(activeTiles.size());
                    const bool hasPrio = _tileLoadPriority.size() >= _tileSrcCount;
                    const bool hasMask = _lastTileVisibleMask.size() == _tileSrcCount;
                    for (size_t i = 0; i < activeTiles.size(); ++i)
                    {
                        const uint32_t t = activeTiles[i];
                        const auto& tr = _tileSrc[t];
                        const float cx=(tr.minAabb[0]+tr.maxAabb[0])*0.5f, cy=(tr.minAabb[1]+tr.maxAabb[1])*0.5f, cz=(tr.minAabb[2]+tr.maxAabb[2])*0.5f;
                        const float dx=cx-cameraPos[0], dy=cy-cameraPos[1], dz=cz-cameraPos[2];
                        keys[i] = TileKey{ hasPrio ? _tileLoadPriority[t] : 0.0f,
                                           hasMask ? (_lastTileVisibleMask[t] ? 0 : 1) : 1,
                                           dx*dx+dy*dy+dz*dz, t };
                    }
                    std::sort(keys.begin(), keys.end(), [](const TileKey& a, const TileKey& b){
                        if (a.prio != b.prio) return a.prio > b.prio;
                        if (a.visible != b.visible) return a.visible < b.visible;
                        if (a.d2 != b.d2) return a.d2 < b.d2;
                        return a.tile < b.tile;
                    });
                    for (size_t i = 0; i < keys.size(); ++i) activeTiles[i] = keys[i].tile;
                }
            }
            // Texture LRU follows tile priority: touch the texture entries of
            // active tiles from the LEAST to the MOST important, so the view's
            // textures end up most recently used. Bounded scan keeps it cheap.
            bool anyTexturePool = false;
            for (const auto& pool : _buffers.texturePools)
                anyTexturePool = anyTexturePool || pool.array != 0;
            if (anyTexturePool && _buffers.textureCount > 1 &&
                _model.materialCount() > 0 && _model.materialData() && _model.textureData())
            {
                // Precompute tile -> unique texture entries once (same idea as
                // _tileChunks): the per-frame touch pass no longer scans
                // instances.
                if (_tileTextures.size() != _tileSrcCount)
                {
                    _tileTextures.assign(_tileSrcCount, {});
                    for (size_t t = 0; t < _tileSrcCount; ++t)
                    {
                        std::vector<uint32_t>& list = _tileTextures[t];
                        const auto& tr = _tileSrc[t];
                        for (uint32_t i = 0; i < tr.instanceCount; ++i)
                        {
                            const uint32_t gid = _instSrc[tr.instanceOffset + i].geometryId;
                            if (gid >= _buffers.geometryCount) continue;
                            const uint32_t mid = _model.geometry(gid).materialId;
                            if (mid == 0 || mid >= _model.materialCount()) continue;
                            const uint32_t tid = _model.materialData()[mid].textureId;
                            if (tid == 0 || tid >= _buffers.textureCount) continue;
                            list.push_back(tid);
                        }
                        std::sort(list.begin(), list.end());
                        list.erase(std::unique(list.begin(), list.end()), list.end());
                    }
                }
                for (size_t k = activeTiles.size(); k-- > 0;)
                {
                    for (uint32_t tid : _tileTextures[activeTiles[k]])
                    {
                        ++_texScanItems;
                        const uint32_t poolIdx =
                            UploadedBuffers::texturePoolForFormat(_model.textureData()[tid].format);
                        auto& pool = _buffers.texturePools[poolIdx];
                        if (tid < pool.lastUse.size())
                            pool.lastUse[tid] = ++_buffers.textureTick;
                    }
                }
            }
            for (uint32_t t : activeTiles)
                ensureInstanceChunksResident(g, _tileSrc[t].instanceOffset, _tileSrc[t].instanceOffset + _tileSrc[t].instanceCount);
        } else if (_instSrcCount > 0) {
            ensureInstanceChunksResident(g, 0, _instSrcCount);
        }
    }

    // Geometry slab residency (flagged): load needed chunks, LRU-evict to slot cap.
    if (_geomResidency.chunked) {
        ensureGeometryForActive(g, tileActivation);
    }

    // Texture pool residency: keep the entries referenced by materials
    // resident, evicting LRU layers when the pool is capped by the budget.
    ensureTexturesResident(g);
}

} // namespace gpu
