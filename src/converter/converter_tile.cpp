#include "converter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "taskflow/taskflow.hpp"
#include "taskflow/algorithm/sort.hpp"

#include "profile.h"

// Spatial Morton tiling (Stage 5): instances are reordered into spatially
// coherent tiles, the tile AABBs and occlusion proxies are built, and the
// property blob is re-indexed to the final instance order.
bool buildTiles(fvm::ModelBuild& model, size_t tileSize, bool autoTileSize,
                bool legacyMorton, tf::Executor& executor)
{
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
                    return false;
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
    return true;
}
