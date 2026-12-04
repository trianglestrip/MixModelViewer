#include "occlusion.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>

namespace gpu {

namespace {

constexpr float kInf = std::numeric_limits<float>::infinity();

// AABB corner order: bit 2 = x max, bit 1 = y max, bit 0 = z max.
inline void cornerOf(const fvm::TileRecord& tile, int i, float out[3])
{
    out[0] = (i & 4) ? tile.maxAabb[0] : tile.minAabb[0];
    out[1] = (i & 2) ? tile.maxAabb[1] : tile.minAabb[1];
    out[2] = (i & 1) ? tile.maxAabb[2] : tile.minAabb[2];
}

// The six quad faces as corner-index loops (winding irrelevant; both faces
// of every quad are rasterized, so the AABB is watertight either way).
constexpr int kFaces[6][4] = {
    {0, 1, 3, 2}, // z = min
    {4, 5, 7, 6}, // z = max
    {0, 1, 5, 4}, // y = min
    {2, 3, 7, 6}, // y = max
    {0, 2, 6, 4}, // x = min
    {1, 3, 7, 5}, // x = max
};

} // namespace

OcclusionCuller::OcclusionCuller(const fvm::Model& model)
    : _model(model)
{
    resize(_width, _height);
}

void OcclusionCuller::resize(int width, int height)
{
    _width = width;
    _height = height;
    _depth.assign(static_cast<size_t>(width) * height, kInf);
}

bool OcclusionCuller::projectTile(size_t tileIndex, const float viewProj[16],
                                  ProjectedTile* out) const
{
    const fvm::TileRecord& tile = _model.tileData()[tileIndex];
    out->onScreen = false;
    out->zMin = kInf;
    out->zMax = -kInf;
    float minX = kInf, minY = kInf, maxX = -kInf, maxY = -kInf;
    for (int i = 0; i < 8; ++i)
    {
        float p[3];
        cornerOf(tile, i, p);
        const float cx = viewProj[0] * p[0] + viewProj[4] * p[1] + viewProj[8] * p[2] + viewProj[12];
        const float cy = viewProj[1] * p[0] + viewProj[5] * p[1] + viewProj[9] * p[2] + viewProj[13];
        const float cw = viewProj[3] * p[0] + viewProj[7] * p[1] + viewProj[11] * p[2] + viewProj[15];
        if (cw <= 0.0f)
        {
            // Behind the near plane / degenerate: keep the tile visible
            // (conservative) and skip its depth contribution.
            return false;
        }
        const float invW = 1.0f / cw;
        const float ndcX = cx * invW;
        const float ndcY = cy * invW;
        const float ndcZ = viewProj[2] * p[0] + viewProj[6] * p[1] + viewProj[10] * p[2] + viewProj[14];
        const float z = ndcZ * invW; // D3D-style depth range [0, 1]
        out->sx[i] = (ndcX * 0.5f + 0.5f) * static_cast<float>(_width);
        out->sy[i] = (0.5f - ndcY * 0.5f) * static_cast<float>(_height);
        out->sz[i] = z;
        out->zMin = std::min(out->zMin, z);
        out->zMax = std::max(out->zMax, z);
        minX = std::min(minX, out->sx[i]);
        minY = std::min(minY, out->sy[i]);
        maxX = std::max(maxX, out->sx[i]);
        maxY = std::max(maxY, out->sy[i]);
    }
    out->minX = std::max(0, static_cast<int>(std::floor(minX)));
    out->minY = std::max(0, static_cast<int>(std::floor(minY)));
    out->maxX = std::min(_width - 1, static_cast<int>(std::ceil(maxX)));
    out->maxY = std::min(_height - 1, static_cast<int>(std::ceil(maxY)));
    out->onScreen = out->minX <= out->maxX && out->minY <= out->maxY;
    return true;
}

uint32_t OcclusionCuller::rasterizeTile(const ProjectedTile& tile, bool write)
{
    const int minX = tile.minX, minY = tile.minY, maxX = tile.maxX, maxY = tile.maxY;
    if (minX > maxX || minY > maxY) return 0;
    uint32_t visiblePixels = 0;
    for (const int* face : kFaces)
    {
        // Fan split: (f0,f1,f2) + (f0,f2,f3) shares the f0-f2 diagonal and
        // covers the quad exactly. A strip-style (f0,f1,f2)+(f1,f2,f3) split
        // would leave the wedge between the two diagonals uncovered, poking
        // INF holes into the depth buffer through which every later tile
        // "sees" through - occlusion would never fire.
        for (int t = 0; t < 2; ++t)
        {
            const int ia = face[0];
            const int ib = face[t == 0 ? 1 : 2];
            const int ic = face[t == 0 ? 2 : 3];
            float ax = tile.sx[ia], ay = tile.sy[ia];
            float bx = tile.sx[ib], by = tile.sy[ib];
            float cx = tile.sx[ic], cy = tile.sy[ic];
            float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
            if (std::fabs(area) < 1e-6f) continue;
            if (area < 0.0f)
            {
                // Make the winding CCW so the inside test is uniformly >= 0.
                // (ib/ic stay untouched: they only feed zMin/zMax, which are
                // symmetric under the vertex swap.)
                std::swap(bx, cx);
                std::swap(by, cy);
                area = -area;
            }
            const float zMin = std::min(tile.sz[ia], std::min(tile.sz[ib], tile.sz[ic]));
            const float zMax = std::max(tile.sz[ia], std::max(tile.sz[ib], tile.sz[ic]));
            // Edge functions E(p) = cross(b - a, p - a), positive inside the
            // CCW (in coordinate space) triangle. Rejecting E < -inflate
            // keeps the interior plus a conservative band around each edge.
            //   cross(b-a, p-a) = (bx-ax)(py-ay) - (by-ay)(px-ax)
            //                   = (ay-by)(px-ax) + (bx-ax)(py-ay)
            const float e0dx = ay - by, e0dy = bx - ax;
            const float e1dx = by - cy, e1dy = cx - bx;
            const float e2dx = cy - ay, e2dy = ax - cx;
            const int startX = std::max(minX, static_cast<int>(std::floor(std::min({ax, bx, cx}))) - 1);
            const int endX = std::min(maxX, static_cast<int>(std::ceil(std::max({ax, bx, cx}))) + 1);
            const int startY = std::max(minY, static_cast<int>(std::floor(std::min({ay, by, cy}))) - 1);
            const int endY = std::min(maxY, static_cast<int>(std::ceil(std::max({ay, by, cy}))) + 1);
            const float inflate = (std::fabs(e0dx) + std::fabs(e0dy) +
                                   std::fabs(e1dx) + std::fabs(e1dy) +
                                   std::fabs(e2dx) + std::fabs(e2dy)) * 0.5f;
            // Incremental evaluation: E(x + 1, y) = E(x, y) + eDx and
            // E(x, y + 1) = E(x, y) + eDy, so the inner loop is adds only.
            const float px0 = static_cast<float>(startX) + 0.5f;
            const float py0 = static_cast<float>(startY) + 0.5f;
            float e0row = e0dx * (px0 - ax) + e0dy * (py0 - ay);
            float e1row = e1dx * (px0 - bx) + e1dy * (py0 - by);
            float e2row = e2dx * (px0 - cx) + e2dy * (py0 - cy);
            for (int y = startY; y <= endY; ++y)
            {
                float e0 = e0row, e1 = e1row, e2 = e2row;
                size_t di = static_cast<size_t>(y) * _width + startX;
                for (int x = startX; x <= endX; ++x, ++di, e0 += e0dx, e1 += e1dx, e2 += e2dx)
                {
                    if (e0 >= -inflate && e1 >= -inflate && e2 >= -inflate)
                    {
                        const float d = _depth[di];
                        if (zMin < d)
                        {
                            ++visiblePixels;
                            // Probe mode: one unoccluded pixel decides the
                            // tile is visible - stop immediately.
                            if (!write) return visiblePixels;
                            // Fresh pixels (d == inf) take the box's far
                            // depth outright; zMax > inf can never hold, so
                            // the comparison alone would leave the buffer
                            // empty forever and nothing would ever occlude.
                            if (d == kInf || zMax > d) _depth[di] = zMax;
                        }
                    }
                }
                e0row += e0dy;
                e1row += e1dy;
                e2row += e2dy;
            }
        }
    }
    return visiblePixels;
}

uint32_t OcclusionCuller::compute(const float viewProj[16], const float frustum[24],
                                  const float eye[3])
{
    const auto t0 = std::chrono::high_resolution_clock::now();
    const size_t tileCount = _model.tileCount();
    const fvm::TileRecord* tiles = _model.tileData();
    _mask.assign(tileCount, 0);
    if (tileCount == 0)
    {
        _lastCpuMs = 0.0;
        return 0;
    }

    // Near-to-far order by tile-center distance, ascending.
    _order.resize(tileCount);
    _orderDist.resize(tileCount);
    for (size_t t = 0; t < tileCount; ++t)
    {
        const float cx = (tiles[t].minAabb[0] + tiles[t].maxAabb[0]) * 0.5f - eye[0];
        const float cy = (tiles[t].minAabb[1] + tiles[t].maxAabb[1]) * 0.5f - eye[1];
        const float cz = (tiles[t].minAabb[2] + tiles[t].maxAabb[2]) * 0.5f - eye[2];
        _orderDist[t] = cx * cx + cy * cy + cz * cz;
        _order[t] = static_cast<uint32_t>(t);
    }
    std::sort(_order.begin(), _order.end(),
              [this](uint32_t a, uint32_t b) { return _orderDist[a] < _orderDist[b]; });

    std::fill(_depth.begin(), _depth.end(), kInf);
    uint32_t visibleTiles = 0;
    ProjectedTile proj;
    // Optional per-tile dump for diagnosing over-culling (FVM_OCCL_DEBUG).
    const bool dump = std::getenv("FVM_OCCL_DEBUG") != nullptr;
    static bool dumpOnce = true;
    for (uint32_t t : _order)
    {
        const fvm::TileRecord& tile = tiles[t];
        bool visible = true;

        // Frustum test, p-vertex style, same semantics as the GPU tile pass.
        for (int f = 0; f < 6 && visible; ++f)
        {
            const float* plane = frustum + f * 4;
            const float px = plane[0] >= 0.0f ? tile.maxAabb[0] : tile.minAabb[0];
            const float py = plane[1] >= 0.0f ? tile.maxAabb[1] : tile.minAabb[1];
            const float pz = plane[2] >= 0.0f ? tile.maxAabb[2] : tile.minAabb[2];
            if (plane[0] * px + plane[1] * py + plane[2] * pz + plane[3] < 0.0f)
                visible = false;
        }

        // One conservative rasterization pass does both jobs: it counts the
        // pixels where the tile's box is in front of the recorded far depth
        // (any such pixel keeps the tile visible) and records the box's far
        // surface exactly at those pixels. Depth is written only where the
        // tile is genuinely frontmost, so a fully occluded tile writes
        // nothing and cannot corrupt the occlusion data. Off-screen boxes
        // (frustum passed but the projection left the viewport - numerical
        // corner) and boxes with a corner behind the near plane stay
        // conservatively visible and contribute no depth.
        if (visible && projectTile(t, viewProj, &proj) && proj.onScreen)
        {
            if (rasterizeTile(proj, /*write=*/true) == 0)
                visible = false;
        }

        if (visible)
        {
            ++visibleTiles;
            _mask[t] = 1;
        }
        if (dump)
        {
            static FILE* csv = nullptr;
            if (!csv)
            {
                csv = std::fopen("build/verify/occl_dump.csv", "w");
                if (csv)
                    std::fprintf(csv,
                                 "tile,cx,cy,cz,zmin,zmax,minx,miny,maxx,maxy,visible\n");
            }
            if (csv && dumpOnce)
            {
                const fvm::TileRecord& rec = tiles[t];
                std::fprintf(csv, "%u,%.2f,%.2f,%.2f,%.6f,%.6f,%d,%d,%d,%d,%d\n",
                             t,
                             0.5 * (rec.minAabb[0] + rec.maxAabb[0]),
                             0.5 * (rec.minAabb[1] + rec.maxAabb[1]),
                             0.5 * (rec.minAabb[2] + rec.maxAabb[2]),
                             proj.zMin, proj.zMax, proj.minX, proj.minY,
                             proj.maxX, proj.maxY, visible ? 1 : 0);
            }
        }
    }

    if (dump) dumpOnce = false;
    const auto t1 = std::chrono::high_resolution_clock::now();
    _lastCpuMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
    return visibleTiles;
}

} // namespace gpu
