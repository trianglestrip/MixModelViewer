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
#include "parallel_sort.h"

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
    // Capture the immutable command template once. The command buffers are
    // still the full-array ones from upload() at this point; later slab
    // reloads only rewrite baseVertex/firstIndex from this copy instead of
    // reading every ring slot back (9x3 synchronous glGetBufferSubData).
    {
        auto readCommands = [&](unsigned int buf,
                                std::vector<DrawElementsIndirectCommand>& out) {
            if (!buf) return;
            const size_t count = _buffers.commandCount();
            out.assign(count, DrawElementsIndirectCommand{});
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
            g->glGetBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                                  static_cast<GLsizeiptr>(count * sizeof(DrawElementsIndirectCommand)),
                                  out.data());
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        };
        readCommands(_buffers.commandSsbo[0], _slabCmdTemplate);
        readCommands(_buffers.pickCommandSsbo, _slabPickCmdTemplate);
    }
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
        // positionCount is components (vertexCount * 3): convert to vertices.
        ci.vertexCount = (v1 + (uint32_t)(g1.positionCount / 3u)) - ci.vertexStart;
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
    // The immutable fields (count/firstIndex/baseVertex/baseInstance) are
    // taken from the CPU template captured in initGeometrySlab; only
    // baseVertex/firstIndex change with the slot. `instanceCount` is written
    // by the cull shader and cleared by resetSlot every frame, so the
    // template's value is irrelevant - zero it for clarity.
    auto patchCmdBuf=[&](unsigned int buf, const std::vector<DrawElementsIndirectCommand>& tmpl){
        if(!buf || tmpl.size() < _buffers.commandCount()) return;
        const size_t triBase = 0;
        const size_t edgeOff = _buffers.geometryCount;
        const size_t rescueOff = _buffers.rescueTriangleCommandIndex();
        // Only the chunk's commands are rewritten; other geometries keep
        // whatever the cull shader last wrote. instanceCount is cleared by
        // resetSlot every frame before the cull re-populates it.
        std::vector<DrawElementsIndirectCommand> cmds(ci.geomCount);
        std::vector<DrawElementsIndirectCommand> ecmds(ci.geomCount);
        std::vector<DrawElementsIndirectCommand> rcmds(ci.geomCount);
        for(uint32_t i=0;i<ci.geomCount;++i){
            const uint32_t gi = ci.firstGeom+i;
            cmds[i] = tmpl[triBase + gi];
            cmds[i].instanceCount = 0;
            cmds[i].baseVertex=recs[i].baseVertex;
            cmds[i].firstIndex=recs[i].firstIndex;
            const auto gv=_model.geometry(gi);
            const uint32_t edgeOffGeom = (gv.edges && _model.edgesBase()) ? static_cast<uint32_t>(gv.edges - _model.edgesBase()) : ci.edgeStart;
            const uint32_t eDelta = edgeOffGeom - ci.edgeStart;
            ecmds[i] = tmpl[edgeOff + gi];
            ecmds[i].instanceCount = 0;
            ecmds[i].baseVertex=recs[i].baseVertex;
            ecmds[i].firstIndex=(uint32_t)((size_t)slot*maxE + eDelta);
            rcmds[i] = tmpl[rescueOff + gi];
            rcmds[i].instanceCount = 0;
            rcmds[i].baseVertex=recs[i].baseVertex;
            rcmds[i].firstIndex=recs[i].firstIndex;
        }
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
        auto write=[&](size_t index, const std::vector<DrawElementsIndirectCommand>& v){
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER,
                               (GLintptr)(index*sizeof(DrawElementsIndirectCommand)),
                               (GLsizeiptr)(v.size()*sizeof(DrawElementsIndirectCommand)), v.data());
        };
        write(triBase + ci.firstGeom, cmds);
        write(edgeOff + ci.firstGeom, ecmds);
        write(rescueOff + ci.firstGeom, rcmds);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    };
    for(int k=0;k<UploadedBuffers::kFrameRingSlots;++k)
        patchCmdBuf(_buffers.commandSsbo[k], _slabCmdTemplate);
    patchCmdBuf(_buffers.pickCommandSsbo, _slabPickCmdTemplate);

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
    // The slab allocates a UV slot region (2 floats per vertex) whenever the
    // model carries UVs; leaving it out made the budget divide a too-small
    // slot size into the geometry budget and overshoot it by the UV share
    // (S1_Combined at 128 MB: 31 slots x 5.9 MB = 182 MB vs a 106 MB budget).
    const size_t uvBytes = (_buffers.uvVbo != 0)
        ? static_cast<size_t>(maxV) * 2 * sizeof(float)
        : 0;
    return static_cast<size_t>(maxV) * 6 + static_cast<size_t>(maxV) * 2 +
           static_cast<size_t>(std::max(maxI, 1u)) * sizeof(uint32_t) +
           static_cast<size_t>(std::max(maxE, 1u)) * sizeof(uint32_t) + uvBytes;
}

uint32_t Pipeline::geometryMaxChunksPerTile() const
{
    uint32_t worst = 0;
    for (const auto& list : _tileChunks)
        worst = std::max<uint32_t>(worst, static_cast<uint32_t>(list.size()));
    return worst;
}

void Pipeline::cancelGeometrySlabConfig()
{
    if (!_geomResidency.chunked) return;
    _geomResidency.chunked = false;
    _geomResidency.chunkCount = 0;
    _geomResidency.slotCount = 0;
    _geomResidency.residentChunkCount = 0;
    _geomChunks.clear();
    _geomRecordsOrig.clear();
    _tileChunks.clear();
    _geomResidency.slotOfChunk.clear();
    _geomResidency.chunkOfSlot.clear();
    _geomResidency.lastUse.clear();
    _geomResidency.chunkPriority.clear();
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


void Pipeline::setTileLoadPriority(const std::vector<float>* priorities)
{
    if (priorities && !priorities->empty())
        _tileLoadPriority = *priorities;
    else
        _tileLoadPriority.clear();
}

void Pipeline::setTileLoadOrder(const std::vector<uint32_t>* order)
{
    if (order && !order->empty())
        _tileLoadOrder = *order;
    else
        _tileLoadOrder.clear();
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
            // Reuse the last order when every sort input is unchanged: the
            // camera rests, the activation set is stable and neither the Hi-Z
            // mask nor the scheduler priority moved. Byte compares are O(T)
            // and far cheaper than the O(T log T) sort.
            const size_t cmpTiles = std::min<size_t>(tileActivation.size(), _tileSrcCount);
            const bool sameEye =
                std::fabs(cameraPos[0] - _instSortEye[0]) +
                std::fabs(cameraPos[1] - _instSortEye[1]) +
                std::fabs(cameraPos[2] - _instSortEye[2]) < 1e-3f;
            const bool sameInputs = _instSortValid && sameEye &&
                _instSortActivation.size() == cmpTiles &&
                std::memcmp(_instSortActivation.data(), tileActivation.data(), cmpTiles) == 0 &&
                _instSortMask.size() == _lastTileVisibleMask.size() &&
                (_instSortMask.empty() ||
                 std::memcmp(_instSortMask.data(), _lastTileVisibleMask.data(),
                             _instSortMask.size() * sizeof(uint8_t)) == 0) &&
                _instSortPriority.size() == _tileLoadPriority.size() &&
                (_instSortPriority.empty() ||
                 std::memcmp(_instSortPriority.data(), _tileLoadPriority.data(),
                             _instSortPriority.size() * sizeof(float)) == 0) &&
                _instSortOrder.size() == activeTiles.size();
            if (sameInputs)
            {
                activeTiles = _instSortOrder;
            }
            else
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
                    // Walk the scheduler's priority order instead of
                    // re-sorting: O(T) with no key build and no sort. Hi-Z
                    // visibility splits it into two passes (visible first),
                    // the same primary order the sort used.
                    const bool canWalk = _tileLoadOrder.size() >= _tileSrcCount;
                    if (_asyncInstSort)
                    {
                        struct TileKey { float prio; int32_t visible; float d2; uint32_t tile; };
                        auto makeKeys = [&]() {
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
                            return keys;
                        };
                        const auto keyCmp = [](const TileKey& a, const TileKey& b){
                            if (a.prio != b.prio) return a.prio > b.prio;
                            if (a.visible != b.visible) return a.visible < b.visible;
                            if (a.d2 != b.d2) return a.d2 < b.d2;
                            return a.tile < b.tile;
                        };
                        // Harvest a finished sort; the order is at most one
                        // frame stale and only orders IO.
                        if (_instSortPending && _instSortFuture.valid() &&
                            _instSortFuture.wait_for(std::chrono::seconds(0)) ==
                                std::future_status::ready)
                        {
                            _instSortAsyncOrder = _instSortFuture.get();
                            _instSortPending = false;
                        }
                        if (_instSortAsyncOrder.size() == activeTiles.size() &&
                            !_instSortAsyncOrder.empty())
                        {
                            activeTiles = _instSortAsyncOrder;
                            if (!_instSortPending)
                            {
                                auto keys = makeKeys();
                                _instSortFuture = parallelSortExecutor().async(
                                    [keys = std::move(keys), keyCmp]() mutable {
                                        std::sort(keys.begin(), keys.end(), keyCmp);
                                        std::vector<uint32_t> order(keys.size());
                                        for (size_t i = 0; i < keys.size(); ++i)
                                            order[i] = keys[i].tile;
                                        return order;
                                    });
                                _instSortPending = true;
                            }
                        }
                        else
                        {
                            auto keys = makeKeys();
                            parallelSort(keys.begin(), keys.end(), keyCmp, 8192);
                            for (size_t i = 0; i < keys.size(); ++i) activeTiles[i] = keys[i].tile;
                            _instSortAsyncOrder = activeTiles;
                        }
                    }
                    else if (canWalk)
                    {
                        const bool hasMask = _lastTileVisibleMask.size() == _tileSrcCount;
                        activeTiles.clear();
                        for (int pass = 0; pass < 2; ++pass)
                        {
                            for (uint32_t t : _tileLoadOrder)
                            {
                                if (t >= _tileSrcCount || !tileActivation[t]) continue;
                                const bool vis = !hasMask || _lastTileVisibleMask[t] != 0;
                                if ((pass == 0) != vis) continue;
                                activeTiles.push_back(t);
                            }
                            if (!hasMask) break; // single pass without a mask
                        }
                    }
                    else
                    {
                        // No scheduler order yet: precompute the keys once and
                        // sort (the comparator then compares plain fields).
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
                        parallelSort(keys.begin(), keys.end(), [](const TileKey& a, const TileKey& b){
                            if (a.prio != b.prio) return a.prio > b.prio;
                            if (a.visible != b.visible) return a.visible < b.visible;
                            if (a.d2 != b.d2) return a.d2 < b.d2;
                            return a.tile < b.tile;
                        }, 8192);
                        for (size_t i = 0; i < keys.size(); ++i) activeTiles[i] = keys[i].tile;
                    }
                }
                _instSortActivation.assign(tileActivation.begin(),
                                           tileActivation.begin() + cmpTiles);
                _instSortMask = _lastTileVisibleMask;
                _instSortPriority = _tileLoadPriority;
                _instSortEye[0] = cameraPos[0];
                _instSortEye[1] = cameraPos[1];
                _instSortEye[2] = cameraPos[2];
                _instSortValid = true;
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
                            const auto& mrec = _model.materialData()[mid];
                            const uint32_t tid = mrec.textureId;
                            if (tid != 0 && tid < _buffers.textureCount)
                                list.push_back(tid);
                            // Normal maps share the pool: touch them too or
                            // they get evicted while the base color stays.
                            const uint32_t nid = mrec.normalTextureId;
                            if (nid != 0 && nid < _buffers.textureCount)
                                list.push_back(nid);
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
