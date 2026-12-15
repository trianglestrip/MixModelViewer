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

void Pipeline::resetSlot(osg::GLExtensions* g, unsigned int countBuffer, unsigned int commandBuffer)
{
    g->glUseProgram(_resetProgram);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, commandBuffer);
    // Always bound (at least one entry exists) so the reset shader never
    // touches an unbound SSBO.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.tileVisibleSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.lodCountSsbo);
    // Shared proxy list count (interaction LOD degrade): cleared here so
    // the next cull pass starts from an empty list. The buffer is shared
    // across ring slots - safe because reset/cull/draw of consecutive
    // frames execute strictly in command-stream order.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 18, _buffers.tileDrawnSsbo);
    // One thread per command or per tile, whichever array is larger. The
    // command array holds two entries MORE than the count array per geometry
    // (the edge command and the trailing proxy command), so the dispatch must
    // cover commandCount() for instanceCount to be cleared every frame - a
    // legacy file (tileCount 0) would otherwise keep accumulating it.
    const size_t resetItems = std::max(_buffers.commandCount(), _buffers.tileCount);
    const uint32_t groups = (static_cast<uint32_t>(std::max<size_t>(resetItems, 1)) + 63) / 64;
    if (groups > 0) g->glDispatchCompute(groups, 1, 1);
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
}

bool Pipeline::cullTilePhase(osg::GLExtensions* g, const float viewProj[16],
                             const float frustum[24])
{
    // --- Phase 1: tile-level frustum test -----------------------------------
    // Skipped when the whole scene box is inside the frustum (or frustum
    // culling is disabled): every tile would pass, so the dispatch, the
    // barrier and the phase-2 tileVisible loads are pure overhead.
    bool allVisible = !_frustumCulling;
    if (!allVisible && _sceneBoxValid &&
        boxInFrustum(frustum, _sceneMin, _sceneMax))
    {
        allVisible = true;
    }
    // The Hi-Z pyramid belongs to exactly one viewpoint. If the camera moved
    // since it was built, the tile test would cull geometry that is visible
    // now - and the hole would persist, because a tile sitting behind other
    // geometry does not change the depth buffer when it disappears. So the
    // pyramid is used only while the camera holds still; during navigation
    // the frustum-only tile pass runs instead.
    bool hizUsable = _hizEnabled && _hizReady && _buffers.tileCount > 0;
    if (hizUsable)
    {
        const float ex = _lastCameraPos[0] - _hizBuildEye[0];
        const float ey = _lastCameraPos[1] - _hizBuildEye[1];
        const float ez = _lastCameraPos[2] - _hizBuildEye[2];
        const bool eyeSame = _hizBuildEyeValid && (ex * ex + ey * ey + ez * ez) <= 1e-8f;
        if (eyeSame)
            ++_stats.hizUsedFrames;
        else
        {
            hizUsable = false;
            ++_stats.hizSkippedFrames;
        }
    }

    if (_hizEnabled && _hizReady && _buffers.tileCount > 0 && hizUsable)
    {
        // Phase 1.5: conservative tile test against the previous frame's
        // max-depth pyramid. Replaces the frustum-only tile pass; the
        // "whole scene inside the frustum" shortcut must not skip it, or
        // occlusion would silently turn off exactly when the camera is
        // inside the model.
        allVisible = false;
        // Static-viewpoint reuse: the test is a pure function of the pyramid,
        // the eye and the static AABBs, all unchanged since the last dispatch
        // (a scene mutation triggers a pyramid rebuild and bumps the seq).
        // Skip the resample; the buffer still holds the correct mask.
        static const bool noTileMaskCache =
            std::getenv("FVM_NO_TILE_MASK_CACHE") != nullptr;
        if (!noTileMaskCache && _tileMaskCached && _tileMaskHizSeq == _hizBuildSeq &&
            std::memcmp(_tileMaskViewProj, viewProj, sizeof(_tileMaskViewProj)) == 0)
            return allVisible;
        const SharedPrograms& s = sharedPrograms();
        static const bool logHiZ = std::getenv("FVM_HIZ_DEBUG") != nullptr;
        static bool hizBranchLogged = false;
        if (logHiZ && !hizBranchLogged)
        {
            std::printf("[hiz] cull branch: program=%u levels=%d size=%dx%d samplerLoc=%d\n",
                        s.hizTest, _hizLevels, _hizW, _hizH, s.uHizSamplers);
            hizBranchLogged = true;
        }
        g->glUseProgram(s.hizTest);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.tileSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.tileVisibleSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.proxySsbo);
        if (s.uHizHasProxies >= 0)
            g->glUniform1ui(s.uHizHasProxies, _buffers.proxyCount > 0 ? 1u : 0u);
        if (s.uHizViewProj >= 0) g->glUniformMatrix4fv(s.uHizViewProj, 1, GL_FALSE, viewProj);
        if (s.uHizFrustum >= 0) g->glUniform4fv(s.uHizFrustum, 6, frustum);
        if (s.uHizDisableFrustum >= 0)
            g->glUniform1ui(s.uHizDisableFrustum, _frustumCulling ? 0u : 1u);
        if (s.uHizLevels >= 0) g->glUniform1i(s.uHizLevels, _hizLevels);
        if (s.uHizFullSize >= 0)
            g->glUniform2f(s.uHizFullSize, static_cast<float>(_hizW), static_cast<float>(_hizH));
        {
            using GetTexHandleProc = GLuint64 (APIENTRY *)(GLuint);
            using MakeResidentProc = void (APIENTRY *)(GLuint64);
            using UniformHandlevProc = void (APIENTRY *)(GLint, GLsizei, const GLuint64*);
            static auto getTexHandle = reinterpret_cast<GetTexHandleProc>(wglGetProcAddress("glGetTextureHandleARB"));
            static auto makeResident = reinterpret_cast<MakeResidentProc>(wglGetProcAddress("glMakeTextureHandleResidentARB"));
            static auto uniformHandlev = reinterpret_cast<UniformHandlevProc>(wglGetProcAddress("glUniformHandleui64vARB"));
            if (getTexHandle && makeResident && uniformHandlev && s.uHizSamplers >= 0) {
                GLuint64 handles[8];
                for (int i = 0; i < 8; ++i) {
                    GLuint tex = (i < _hizLevels ? _hizTex[i] : _hizTex[0]);
                    handles[i] = getTexHandle(tex);
                    makeResident(handles[i]);
                }
                uniformHandlev(s.uHizSamplers, 8, handles);
            } else {
                for (int i = 0; i < 8; ++i) {
                    g->glActiveTexture(GL_TEXTURE0 + i);
                    ::glBindTexture(GL_TEXTURE_2D, i < _hizLevels ? _hizTex[i] : _hizTex[0]);
                    if (s.uHizSamplers >= 0) g->glUniform1i(s.uHizSamplers + i, i);
                }
            }
        }
        const uint32_t tileGroups = (static_cast<uint32_t>(_buffers.tileCount) + 63) / 64;
        g->glDispatchCompute(tileGroups, 1, 1);
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        g->glActiveTexture(GL_TEXTURE0);
        _tilePassRan = true;
        _tileMaskCached = true;
        _tileMaskHizSeq = _hizBuildSeq;
        std::memcpy(_tileMaskViewProj, viewProj, sizeof(_tileMaskViewProj));
    }
    else if (_buffers.tileCount > 0 && !allVisible)
    {
        g->glUseProgram(_tileCullProgram);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.tileSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.tileVisibleSsbo);
        if (_uFrustumTile >= 0) g->glUniform4fv(_uFrustumTile, 6, frustum);
        if (_uDisableFrustumTile >= 0)
            g->glUniform1ui(_uDisableFrustumTile, _frustumCulling ? 0u : 1u);

        const uint32_t tileGroups = (static_cast<uint32_t>(_buffers.tileCount) + 63) / 64;
        g->glDispatchCompute(tileGroups, 1, 1);
        // Phase 2 reads tileVisible, so make the flags visible to the next
        // compute dispatch.
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        // The frustum-only mask must not be mistaken for a Hi-Z cache entry.
        _tilePassRan = true;
        _tileMaskCached = false;
    }

    return allVisible;
}

void Pipeline::cull(osg::GLExtensions* g, const float viewProj[16],
                    const float frustum[24], const std::vector<uint8_t>& tileActivation,
                    unsigned int countBuffer, unsigned int commandBuffer,
                    bool allowProxy, bool rescue)
{
    const bool allVisible = cullTilePhase(g, viewProj, frustum);

    // --- Phase 2: per-tile instance pass ------------------------------------
    if (_timerActive) g->glQueryCounter(_tsA[_tsSlot], GL_TIMESTAMP);
    g->glUseProgram(_cullProgram);

    // Bindless buffer (NV_shader_buffer_load): buffers resident + GPU addresses acquired (enabled/checked).
    // SSBO binding stays name-based for correctness (address-range/pointer paths not viable on this stack).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, commandBuffer);
    // Always bound: the shader branches on uHasTiles, but the bindings must
    // reference real buffers regardless of the file's tile table.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.tileSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, _buffers.tileVisibleSsbo);
    // Per-geometry AABB for the world-space instance bound (the frustum test
    // must not assume geometry is centred on the instance translation).
    // Binding 7: 5 is the tile table in this program (the draw program keeps
    // the geometry records at 5; binding points are per-program usage).
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.geometrySsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.tileActivationSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 9, _buffers.lodCountSsbo);
    // Shared proxy list (binding 10): only written when uProxyCmdIndex is
    // enabled, always bound so the block is never unbound.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 10, _buffers.proxyListSsbo);
    // Selection mask (binding 11): isolate mode gates the per-instance work
    // in this dispatch, so it must be bound here and in the draw pass.
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, _buffers.selectionSsbo);
    {
        const SharedPrograms& sp = sharedPrograms();
        // Interaction LOD proxy: while armed this frame, uLodPx becomes the
        // proxy threshold (overriding the telemetry-only value) and
        // below-px instances are routed to the proxy list + the extra
        // command instead of their geometry's compact list. renderPick
        // passes allowProxy = false, so picking always sees full geometry.
        const bool proxyActive = allowProxy && lodProxyActive() && !rescue;
        if (sp.uLodPx >= 0)
            g->glUniform1f(sp.uLodPx, proxyActive ? _lodProxyPx : _lodPx);
        if (sp.uPixelScale >= 0) g->glUniform1f(sp.uPixelScale, _pixelScale);
        if (sp.uCameraPosCull >= 0)
            g->glUniform3fv(sp.uCameraPosCull, 1, _lastCameraPos);
        if (sp.uClipEnabledCull >= 0)
            g->glUniform1ui(sp.uClipEnabledCull, _clipEnabled ? 1u : 0u);
        if (sp.uClipAxisCull >= 0)
        {
            const float axis[3] = {_clipAxis == 0 ? 1.0f : 0.0f,
                                   _clipAxis == 1 ? 1.0f : 0.0f,
                                   _clipAxis == 2 ? 1.0f : 0.0f};
            g->glUniform3fv(sp.uClipAxisCull, 1, axis);
        }
        if (sp.uClipValueCull >= 0) g->glUniform1f(sp.uClipValueCull, _clipValue);
        if (sp.uClipInvertCull >= 0)
            g->glUniform1ui(sp.uClipInvertCull, _clipInvert ? 1u : 0u);
        if (sp.uProxyCmdIndex >= 0)
            g->glUniform1ui(sp.uProxyCmdIndex,
                            proxyActive
                                ? static_cast<unsigned int>(_buffers.proxyCommandIndex())
                                : 0xFFFFFFFFu);
        // Feature edges: the cull pass fills the second command half only
        // while the edge pass will actually run (same frame decision).
        if (sp.uEdgeCmdBase >= 0)
            g->glUniform1ui(sp.uEdgeCmdBase,
                            (!rescue && _edgesEnabled && _buffers.hasEdges)
                                ? static_cast<unsigned int>(_buffers.geometryCount)
                                : 0xFFFFFFFFu);
        // Rescue pass: write into the rescue command/count segments. The
        // counts were seeded from the pass-1 counts, so compact-list slots
        // are only appended and the second MDI draws just those instances.
        if (sp.uCommandBase >= 0)
            g->glUniform1ui(sp.uCommandBase,
                            rescue ? static_cast<unsigned int>(_buffers.rescueTriangleCommandIndex())
                                   : 0u);
        if (sp.uCountBase >= 0)
            g->glUniform1ui(sp.uCountBase,
                            rescue ? static_cast<unsigned int>(_buffers.rescueCountIndex())
                                   : 0u);
        if (sp.uRescuePass >= 0)
            g->glUniform1ui(sp.uRescuePass, rescue ? 1u : 0u);
    }

    if (_uFrustum >= 0) g->glUniform4fv(_uFrustum, 6, frustum);
    if (_uDisableFrustum >= 0) g->glUniform1ui(_uDisableFrustum, _frustumCulling ? 0u : 1u);
    if (_uHasTiles >= 0) g->glUniform1ui(_uHasTiles, _buffers.tileCount > 0 ? 1u : 0u);
    const bool allVis = _cullRetestPass ? false : allVisible;
    if (_uAllVisible >= 0) g->glUniform1ui(_uAllVisible, allVis ? 1u : 0u);
    if (_uRetestOccluded >= 0) g->glUniform1ui(_uRetestOccluded, _cullRetestPass ? 1u : 0u);
    if (_uTileCount >= 0) g->glUniform1ui(_uTileCount, static_cast<uint32_t>(_buffers.tileCount));
    if (_uTileSize >= 0) g->glUniform1ui(_uTileSize, static_cast<uint32_t>(_buffers.tileSize));
    if (_uInstanceCount >= 0)
        g->glUniform1ui(_uInstanceCount, static_cast<uint32_t>(_buffers.instanceCount));
    const uint32_t activeTiles = static_cast<uint32_t>(tileActivation.size());
    if (_uActiveTiles >= 0) g->glUniform1ui(_uActiveTiles, activeTiles);
    if (_uGroupsPerTile >= 0)
    {
        const uint32_t groupsPerTile = static_cast<uint32_t>(
            (_buffers.tileSize + 127) / 128);
        g->glUniform1ui(_uGroupsPerTile, std::max<uint32_t>(groupsPerTile, 1u));
    }
    // Small tiles: one workgroup per tile always spawns 128 threads, so a
    // 4-instance tile wastes 124/128 of every workgroup. Switch to the flat
    // per-instance dispatch when a tile fits in a single workgroup; the tile
    // gates then run per thread from the instance's own tileId. FVM_NO_FLAT_CULL=1
    // forces the old dispatch for A/B.
    static const bool noFlatCull = std::getenv("FVM_NO_FLAT_CULL") != nullptr;
    const bool flatDispatch = !_cullRetestPass && !noFlatCull &&
        _buffers.tileCount > 0 && _buffers.tileSize < 128;
    if (_uFlatDispatch >= 0) g->glUniform1ui(_uFlatDispatch, flatDispatch ? 1u : 0u);
    if (_uChunkSizeCull >= 0) g->glUniform1ui(_uChunkSizeCull, _buffers.chunkSize);
    if (_uChunkCountCull >= 0) g->glUniform1ui(_uChunkCountCull, _buffers.chunkCount);
    {
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 && _pageTableBufferAddr != 0 && u64
            && _uInstancesRefCull >= 0 && _uPageTableRefCull >= 0;
        if (_uUseBindlessCull >= 0) g->glUniform1ui(_uUseBindlessCull, use ? 1u : 0u);
        if (use) {
            u64(_uInstancesRefCull, (GLuint64)_instanceBufferAddr);
            u64(_uPageTableRefCull, (GLuint64)_pageTableBufferAddr);
        }
    }
    if (_uIsolate >= 0)
        g->glUniform1ui(_uIsolate, _isolate ? 1u : 0u);
    if (!tileActivation.empty())
    {
        // Activation flags go through an SSBO (binding 8) instead of a
        // 1024-element uniform array: NVIDIA's GLSL->HLSL translator caps
        // constant registers at 1024 and failed to link the compute program
        // on GeForce MX550 with C6020. The staging array lives on the
        // pipeline so the frame loop does not hit the allocator 100x/second.
        // Full mask: one entry per tile. The old 1024-entry cap left every
        // tile past 1024 ungated, so large models ignored progressive
        // streaming entirely.
        const size_t activationCount = std::max<size_t>(1, tileActivation.size());
        _tileUniform.assign(activationCount, 0);
        std::copy(tileActivation.begin(), tileActivation.end(), _tileUniform.begin());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.tileActivationSsbo);
        g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                           static_cast<GLsizeiptr>(activationCount * sizeof(uint32_t)),
                           _tileUniform.data());
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    if (_cullRetestPass && _retestListSsbo != 0 && _lastHizRetestCount > 0) {
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 13, _retestListSsbo);
        const uint32_t groupsPerTile = static_cast<uint32_t>(std::max<size_t>((_buffers.tileSize + 127) / 128, 1));
        g->glDispatchCompute(static_cast<uint32_t>(_lastHizRetestCount) * groupsPerTile, 1, 1);
    } else if (_buffers.tileCount > 0 && !flatDispatch)
    {
        // Sub-chunked tile pass: tileCount * groupsPerTile workgroups, each
        // covering 128 instances of one tile. Workgroups of invisible tiles
        // exit before touching an instance.
        const uint32_t groupsPerTile = static_cast<uint32_t>(
            std::max<size_t>((_buffers.tileSize + 127) / 128, 1));
        g->glDispatchCompute(static_cast<uint32_t>(_buffers.tileCount) * groupsPerTile, 1, 1);
    }
    else
    {
        // Legacy files without a tile table, and tile files with tiles smaller
        // than one workgroup (flatDispatch): one thread per instance.
        const uint32_t groups = (static_cast<uint32_t>(_buffers.instanceCount) + 127) / 128;
        g->glDispatchCompute(groups, 1, 1);
    }
    g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
    if (_timerActive)
    {
        g->glQueryCounter(_tsB[_tsSlot], GL_TIMESTAMP);
        _tsSlot = (_tsSlot + 1) % kTimerSlots;
    }
}

void Pipeline::gatherVisible(osg::GLExtensions* g, unsigned int countBuffer,
                             uint32_t rescueCountBase)
{
    if (!_gatherProgram || !_buffers.gatherSsbo || !_buffers.slotToGeomSsbo) return;
    g->glUseProgram(_gatherProgram);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.instanceSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.compactSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, countBuffer);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, _buffers.slotToGeomSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.gatherSsbo);
    g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 12, _buffers.pageTableSsbo);
    if (_uGatherChunkSize >= 0) g->glUniform1ui(_uGatherChunkSize, _buffers.chunkSize);
    if (_uGatherChunkCount >= 0) g->glUniform1ui(_uGatherChunkCount, _buffers.chunkCount);
    // Pass-1 gather has no rescue segment; the rescue re-gather passes G.
    if (_uGatherRescueCountBase >= 0)
        g->glUniform1ui(_uGatherRescueCountBase, rescueCountBase);
    if (_uGatherInstanceCount >= 0)
        g->glUniform1ui(_uGatherInstanceCount, static_cast<unsigned int>(_buffers.instanceCount));
    {
        using U64Proc = void (APIENTRY *)(GLint, GLuint64);
        static auto u64 = reinterpret_cast<U64Proc>(wglGetProcAddress("glUniformui64NV"));
        const bool use = _bindlessBufferSupported && _instanceBufferAddr != 0 &&
                         _pageTableBufferAddr != 0 && u64 &&
                         _uGatherInstancesRef >= 0 && _uGatherPageTableRef >= 0;
        if (_uGatherUseBindless >= 0) g->glUniform1ui(_uGatherUseBindless, use ? 1u : 0u);
        if (use)
        {
            u64(_uGatherInstancesRef, static_cast<GLuint64>(_instanceBufferAddr));
            u64(_uGatherPageTableRef, static_cast<GLuint64>(_pageTableBufferAddr));
        }
    }
    const uint32_t groups =
        (static_cast<uint32_t>(_buffers.instanceCount) + 63u) / 64u;
    if (groups > 0)
    {
        g->glDispatchCompute(groups, 1, 1);
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | 0x20u /*VERTEX_ATTRIB_ARRAY*/);
    }
}

} // namespace gpu
