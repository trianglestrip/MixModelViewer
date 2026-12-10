#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "pipeline.h"

#include <algorithm>
#include <cstddef>
#include <cstdio>

#include "pipeline_internal.h"

namespace gpu {

// Texture-pool residency: the LRU owns which texture-table entries hold a
// resident layer when the VRAM budget caps the pools below their natural
// size. Split from pipeline_residency.cpp together with its page tables.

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

} // namespace gpu
