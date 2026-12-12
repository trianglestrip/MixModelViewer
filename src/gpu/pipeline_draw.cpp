#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"
#include "pipeline_internal.h"

#include "profile.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace gpu {

void Pipeline::drawTriangleRuns(osg::GLExtensions* g, uint32_t segmentBase,
                                  bool twoPassTransparent)
{
    const uint32_t geomTotal = static_cast<uint32_t>(_buffers.geometryCount);
        if (!twoPassTransparent)
        {
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    static_cast<size_t>(segmentBase) * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(geomTotal),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            return;
        }
        for (const auto& run : _buffers.opaqueRuns)
        {
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    static_cast<size_t>(segmentBase + run.first) * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(run.second - run.first),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        }
}

bool Pipeline::drawEdgesPass(osg::GLExtensions* g, bool twoPassTransparent, bool gatherDraw)
{
    const uint32_t geomTotal = static_cast<uint32_t>(_buffers.geometryCount);
    const bool wireframe = _displayMode == DisplayMode::Wireframe;
    const bool edgesDrawn = _edgesEnabled && !wireframe && _buffers.hasEdges &&
                            _buffers.edgeVao != 0;
    if (edgesDrawn)
    {
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 1);
        ::glEnable(GL_POLYGON_OFFSET_LINE);
        ::glPolygonOffset(-1.0f, -1.0f);
        ::glDepthMask(GL_FALSE);
        g->glBindVertexArray(_buffers.gatherEdgeVao ? _buffers.gatherEdgeVao
                                                    : _buffers.edgeVao);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw,
                           _buffers.gatherEdgeVao ? 1 : 0);
        if (!twoPassTransparent)
        {
            g->glMultiDrawElementsIndirect(
                GL_LINES, GL_UNSIGNED_INT,
                reinterpret_cast<const void*>(
                    _buffers.geometryCount * sizeof(DrawElementsIndirectCommand)),
                static_cast<GLsizei>(_buffers.geometryCount),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        }
        else
        {
            // Two-pass mode: feature edges only for opaque geometries - ink
            // lines on glass would read as solid cracks floating in space.
            for (const auto& run : _buffers.opaqueRuns)
            {
                g->glMultiDrawElementsIndirect(
                    GL_LINES, GL_UNSIGNED_INT,
                    reinterpret_cast<const void*>(
                        static_cast<size_t>(geomTotal + run.first) * sizeof(DrawElementsIndirectCommand)),
                    static_cast<GLsizei>(run.second - run.first),
                    static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            }
        }
        ::glDepthMask(GL_TRUE);
        ::glDisable(GL_POLYGON_OFFSET_LINE);
        g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 0);
    }
    return edgesDrawn;
}

void Pipeline::drawProxyPass(osg::GLExtensions* g, bool wireframe, bool gatherDraw)
{
        // Second MDI: one command at index geometryCount, selected via the
        // byte offset. The cube VAO owns its index buffer; the indirect
        // binding still points at this slot's command buffer. Proxy boxes
        // keep per-instance color and pick-id semantics (identical vertex
        // shader), so the visual language of the scene is preserved.
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, 0);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, 0);
        g->glBindVertexArray(_buffers.cubeVao);
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        g->glMultiDrawElementsIndirect(
            GL_TRIANGLES, GL_UNSIGNED_INT,
            reinterpret_cast<const void*>(
                _buffers.proxyCommandIndex() * sizeof(DrawElementsIndirectCommand)),
            1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
        // VAO 0 (unbind) happens in the shared tail below.
}

bool Pipeline::drawRescuePass(osg::GLExtensions* g, int slot, const float viewProj[16],
                              const float frustum[24], const std::vector<uint8_t>& tileActivation,
                              const float cameraPos[3], int width, int height,
                              bool twoPassTransparent, bool wireframe)
{
    bool rescueDrawn = false;
    // --- GPU two-pass occlusion rescue (opt-in) ---------------------------
    // Second pass inside the same frame: rebuild the pyramid from the depth
    // pass 1 just wrote, re-test the tiles Hi-Z rejected, and draw only the
    // rescued instances through the rescue command segment.
    if (_hizRescue && _hizEnabled && _retestListSsbo != 0 && _lastHizRetestCount > 0)
    {
        updateHiZ(g, width, height, cameraPos);
        _hizFreshForFrame = true;
        // Seed the rescue counts with the pass-1 counts: rescue slots then
        // continue after the pass-1 entries instead of overwriting them.
        const PFNGLCOPYBUFFERSUBDATAPROC copyFn = copyBufferSubData();
        if (copyFn)
        {
            g->glBindBuffer(GL_COPY_READ_BUFFER, _buffers.countSsbo[slot]);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, _buffers.countSsbo[slot]);
            copyFn(GL_COPY_READ_BUFFER, 0, GL_COPY_WRITE_BUFFER,
                   static_cast<GLintptr>(_buffers.rescueCountIndex() * sizeof(uint32_t)),
                   static_cast<GLsizeiptr>(_buffers.geometryCount * sizeof(uint32_t)));
            g->glBindBuffer(GL_COPY_READ_BUFFER, 0);
            g->glBindBuffer(GL_COPY_WRITE_BUFFER, 0);

            _cullRetestPass = true;
            cull(g, viewProj, frustum, tileActivation,
                 _buffers.countSsbo[slot], _buffers.commandSsbo[slot],
                 /*allowProxy=*/false, /*rescue=*/true);
            _cullRetestPass = false;
            // Re-gather: the rescue appended compact-list slots after pass 1.
            gatherVisible(g, _buffers.countSsbo[slot],
                          static_cast<uint32_t>(_buffers.rescueCountIndex()));
            // Second MDI over the rescue triangle segment. The command's
            // baseInstance points at the appended range, so pass-1 instances
            // are never redrawn.
            if (_buffers.gatherVao != 0)
            {
                g->glUseProgram(_drawProgram);
                g->glBindVertexArray(_buffers.gatherVao);
                if (_uUseInstanceAttributesDraw >= 0)
                    g->glUniform1i(_uUseInstanceAttributesDraw, 1);
                if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
                g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
                // The rescue cull/gather compute above rebound SSBO units
                // 5/7 (and Hi-Z may have clobbered texture units 4/5):
                // restore the draw bindings before issuing the MDI.
                bindDrawBuffers(g);
                if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
                drawTriangleRuns(g, static_cast<uint32_t>(_buffers.rescueTriangleCommandIndex()), twoPassTransparent);
                if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
                rescueDrawn = true;
            }
        }
    }
    return rescueDrawn;
}

void Pipeline::drawTransparentPass(osg::GLExtensions* g, int slot, const float cameraPos[3],
                                   bool gatherDraw, bool wireframe, bool rescueDrawn,
                                   bool mrtIndexedBlend)
{
    // --- Transparent pass (two-pass mode) ----------------------------------
    // Runs after every opaque draw above (main, edges, proxy, rescue), so
    // the depth buffer already holds opaque depth only - transparent
    // surfaces test against it but never write it, and the Hi-Z pyramid the
    // rescue pass built from that depth stays valid. Geometries are drawn
    // far-to-near by their upload-time center distance to the camera; the
    // sort is skipped for very large transparent sets (index order kept).
    // Instances sharing one geometry keep compact-list order - per-instance
    // sorting inside a geometry is the remaining limitation (roadmap 3.2a).
    _transparentSortUsed = false;
    if (_alphaBlend && _buffers.hasTransparency())
    {
        // Cached far-to-near order: resort only when the camera moved by
        // more than 5% of the transparent set's spread since the last sort
        // (per-frame copy+sort was pure overhead for a static camera, and
        // rebuilding the vector allocated every frame).
        const float eyeDx = cameraPos[0] - _transparentSortEye[0];
        const float eyeDy = cameraPos[1] - _transparentSortEye[1];
        const float eyeDz = cameraPos[2] - _transparentSortEye[2];
        const float resortThresh = std::max(_transparentSortRadius * 0.05f, 1e-3f);
        const bool resort = !_transparentSortValid ||
            _transparentOrder.size() != _buffers.transparentGeometries.size() ||
            eyeDx * eyeDx + eyeDy * eyeDy + eyeDz * eyeDz > resortThresh * resortThresh;
        if (resort)
        {
            _transparentOrder = _buffers.transparentGeometries;
            _transparentSortRadius = 0.0f;
            if (_transparentOrder.size() <= 2048 &&
                _buffers.geometryCenters.size() == _buffers.geometryCount &&
                _transparentOrder.size() > 1)
            {
                double cx = 0.0, cy = 0.0, cz = 0.0;
                for (const uint32_t geom : _transparentOrder)
                {
                    cx += _buffers.geometryCenters[geom][0];
                    cy += _buffers.geometryCenters[geom][1];
                    cz += _buffers.geometryCenters[geom][2];
                }
                const double inv = 1.0 / static_cast<double>(_transparentOrder.size());
                cx *= inv; cy *= inv; cz *= inv;
                float radius = 0.0f;
                for (const uint32_t geom : _transparentOrder)
                {
                    const auto& c = _buffers.geometryCenters[geom];
                    const float dx = c[0] - static_cast<float>(cx);
                    const float dy = c[1] - static_cast<float>(cy);
                    const float dz = c[2] - static_cast<float>(cz);
                    radius = std::max(radius, std::sqrt(dx * dx + dy * dy + dz * dz));
                }
                _transparentSortRadius = radius;
                const float ex = cameraPos[0], ey = cameraPos[1], ez = cameraPos[2];
                std::sort(_transparentOrder.begin(), _transparentOrder.end(),
                          [&](uint32_t a, uint32_t b) {
                    const auto& ca = _buffers.geometryCenters[a];
                    const auto& cb = _buffers.geometryCenters[b];
                    const float da = (ca[0] - ex) * (ca[0] - ex) +
                                     (ca[1] - ey) * (ca[1] - ey) +
                                     (ca[2] - ez) * (ca[2] - ez);
                    const float db = (cb[0] - ex) * (cb[0] - ex) +
                                     (cb[1] - ey) * (cb[1] - ey) +
                                     (cb[2] - ez) * (cb[2] - ez);
                    return da > db; // far first
                });
            }
            _transparentSortEye[0] = cameraPos[0];
            _transparentSortEye[1] = cameraPos[1];
            _transparentSortEye[2] = cameraPos[2];
            _transparentSortValid = true;
            _transparentOrderDirty = true;
        }
        // Build the far-to-near command permutation: a tiny compute pass
        // copies commands[order[j]] into the scratch command buffer, so the
        // whole transparent set is ONE multi-draw instead of one per
        // geometry. The order buffer is re-uploaded only when the distance
        // sort was rebuilt.
        const size_t transparentCount = _transparentOrder.size();
        if (_transparentOrderDirty && transparentCount > 0)
        {
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, _buffers.transparentOrderSsbo);
            g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                               static_cast<GLsizeiptr>(transparentCount * sizeof(uint32_t)),
                               _transparentOrder.data());
            g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            _transparentOrderDirty = false;
        }
        // Per-instance far-to-near sort: copies each transparent geometry's
        // visible gather range into the transparent gather buffer, sorted by
        // distance. The copy pass below rewrites baseInstance to the block
        // offset, and the draw binds the transparent VAO. Fall back to the
        // unsorted main gather when the target was not built (no gather path,
        // no transparency, or a deferred upload before rebuild).
        const bool transparentSort =
            gatherDraw && _transparentSortProgram != 0 &&
            _buffers.transparentGatherSsbo != 0 &&
            _buffers.transparentOffsetSsbo != 0 &&
            _buffers.transparentGatherVao != 0 &&
            transparentCount > 0 &&
            std::getenv("FVM_NO_TRANSPARENT_SORT") == nullptr;
        _transparentSortUsed = transparentSort;
        static const bool debugTransparentSort = std::getenv("FVM_TRANSPARENT_DEBUG") != nullptr;
        if (debugTransparentSort)
        {
            static int debugFrames = 0;
            if (++debugFrames <= 3 || debugFrames % 60 == 0)
                std::fprintf(stderr, "[transparent] geoms=%zu sort=%d capacity=%zu\n",
                             transparentCount, transparentSort ? 1 : 0,
                             _buffers.transparentInstanceCapacity);
        }
        if (transparentSort)
        {
            g->glUseProgram(_transparentSortProgram);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.gatherSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.transparentGatherSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.countSsbo[slot]);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.geomOffsetSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, _buffers.transparentOffsetSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, _buffers.transparentOrderSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, _buffers.transparentScratchSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, _buffers.transparentScratchOffsetSsbo);
            g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, _buffers.transparentSortKeySsbo);
            if (_uTransparentSortCamera >= 0)
                g->glUniform3fv(_uTransparentSortCamera, 1, cameraPos);
            g->glDispatchCompute(static_cast<GLuint>(transparentCount), 1, 1);
            g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT);
        }
        g->glUseProgram(_transparentCopyProgram);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, _buffers.commandSsbo[slot]);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, _buffers.transparentOrderSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, _buffers.transparentCmdSsbo);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, _buffers.transparentOffsetSsbo);
        if (_uTransparentCopyCount >= 0)
            g->glUniform1ui(_uTransparentCopyCount, static_cast<GLuint>(transparentCount));
        if (_uTransparentCopyUseGather >= 0)
            g->glUniform1ui(_uTransparentCopyUseGather, transparentSort ? 1u : 0u);
        g->glDispatchCompute(static_cast<GLuint>((transparentCount + 63) / 64), 1, 1);
        g->glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

        // Weighted blended OIT (opt-in): instead of blending in sorted order,
        // accumulate premultiplied color + revealage into two targets and
        // resolve them with one composite pass. Order independent, so the
        // per-instance sort above is only kept for the validate path.
        const bool useOit = _oitEnabled && _offscreenTargets && _rt.oitFbo != 0 &&
                            _oitCompositeProgram != 0;
        if (useOit)
        {
            g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.oitFbo);
            ::glViewport(0, 0, _rt.width, _rt.height);
            // Clear each attachment separately (glClearBufferfv is not
            // exposed by this OSG build): accum = 0, reveal = 1.
            const GLenum att0 = GL_COLOR_ATTACHMENT0;
            const GLenum att1 = GL_COLOR_ATTACHMENT1;
            const GLenum attBoth[] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
            g->glDrawBuffers(1, &att0);
            ::glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
            ::glClear(GL_COLOR_BUFFER_BIT);
            g->glDrawBuffers(1, &att1);
            ::glClearColor(1.0f, 1.0f, 1.0f, 1.0f);
            ::glClear(GL_COLOR_BUFFER_BIT);
            g->glDrawBuffers(2, attBoth);
            g->glEnablei(GL_BLEND, 0);
            g->glBlendFunci(0, GL_ONE, GL_ONE);
            g->glEnablei(GL_BLEND, 1);
            g->glBlendFunci(1, GL_ZERO, GL_ONE_MINUS_SRC_COLOR);
            ::glDepthMask(GL_FALSE);
            g->glUseProgram(_drawProgram);
            if (_uOit >= 0) g->glUniform1i(_uOit, 1);
            g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
            if (_uUseInstanceAttributesDraw >= 0)
                g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
            if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
            if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 0);
            g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.transparentCmdSsbo);
            bindDrawBuffers(g);
            g->glMultiDrawElementsIndirect(
                GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
                static_cast<GLsizei>(transparentCount),
                static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            if (_uOit >= 0) g->glUniform1i(_uOit, 0);

            // Composite over the scene color.
            g->glBindFramebuffer(GL_FRAMEBUFFER, _rt.sceneFbo);
            ::glViewport(0, 0, _rt.width, _rt.height);
            ::glDisable(GL_DEPTH_TEST);
            ::glDisable(GL_BLEND);
            g->glUseProgram(_oitCompositeProgram);
            if (_uOitAccum >= 0)
            {
                g->glActiveTexture(GL_TEXTURE0);
                ::glBindTexture(GL_TEXTURE_2D, _rt.oitAccumTex);
                g->glUniform1i(_uOitAccum, 0);
            }
            if (_uOitReveal >= 0)
            {
                g->glActiveTexture(GL_TEXTURE1);
                ::glBindTexture(GL_TEXTURE_2D, _rt.oitRevealTex);
                g->glUniform1i(_uOitReveal, 1);
            }
            ::glEnable(GL_BLEND);
            ::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
            g->glBindVertexArray(_emptyVao);
            ::glDrawArrays(GL_TRIANGLES, 0, 3);
            ::glDisable(GL_BLEND);
            ::glEnable(GL_DEPTH_TEST);
            ::glDepthMask(GL_TRUE);
            return;
        }
        g->glUseProgram(_drawProgram);
        g->glBindVertexArray(transparentSort ? _buffers.transparentGatherVao
                                             : (gatherDraw ? _buffers.gatherVao
                                                           : _buffers.vao));
        if (_uUseInstanceAttributesDraw >= 0)
            g->glUniform1i(_uUseInstanceAttributesDraw,
                           (transparentSort || gatherDraw) ? 1 : 0);
        if (_uProxyDraw >= 0) g->glUniform1i(_uProxyDraw, -1);
        if (_uEdgeMode >= 0) g->glUniform1i(_uEdgeMode, 0);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.transparentCmdSsbo);
        // Compute passes above (rescue cull/gather, Hi-Z) rebound SSBO and
        // texture units; restore the draw bindings before blending.
        bindDrawBuffers(g);
        ::glEnable(GL_BLEND);
        sceneBlendFunc(mrtIndexedBlend, GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        ::glDepthMask(GL_FALSE);
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_LINE);
        g->glMultiDrawElementsIndirect(
            GL_TRIANGLES, GL_UNSIGNED_INT, nullptr,
            static_cast<GLsizei>(transparentCount),
            static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
        if (rescueDrawn)
        {
            // The rescue segment stays per-geometry (opt-in): its commands
            // are not part of the permutation above, and their baseInstance
            // points into the main gather buffer. Restore that VAO before
            // drawing them.
            g->glBindVertexArray(gatherDraw ? _buffers.gatherVao : _buffers.vao);
            if (_uUseInstanceAttributesDraw >= 0)
                g->glUniform1i(_uUseInstanceAttributesDraw, gatherDraw ? 1 : 0);
            const size_t rescueBase = _buffers.rescueTriangleCommandIndex();
            g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, _buffers.commandSsbo[slot]);
            for (const uint32_t geom : _transparentOrder)
            {
                // Geometries with no instances would issue an empty MDI; skip.
                if (geom < _buffers.geometryCapacity.size() &&
                    _buffers.geometryCapacity[geom] == 0)
                    continue;
                g->glMultiDrawElementsIndirect(
                    GL_TRIANGLES, GL_UNSIGNED_INT,
                    reinterpret_cast<const void*>(
                        (rescueBase + geom) * sizeof(DrawElementsIndirectCommand)),
                    1, static_cast<GLsizei>(sizeof(DrawElementsIndirectCommand)));
            }
        }
        if (wireframe) ::glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
        ::glDepthMask(GL_TRUE);
        ::glDisable(GL_BLEND);
    }
}

} // namespace gpu
