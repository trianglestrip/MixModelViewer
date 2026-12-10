// Plane-vs-AABB test shared by the GPU pipeline's static-frustum shortcut and
// the viewer's CPU tile-visibility mirror.
#pragma once

namespace fvm {

// True when the box is entirely inside all six planes (p-vertex test, same
// semantics as the tile cull shader). `frustum` is 6 planes x (nx, ny, nz, d).
inline bool boxInFrustum(const float frustum[24], const float boxMin[3],
                         const float boxMax[3])
{
    for (int f = 0; f < 6; ++f)
    {
        const float* plane = frustum + f * 4;
        const float px = plane[0] >= 0.0f ? boxMax[0] : boxMin[0];
        const float py = plane[1] >= 0.0f ? boxMax[1] : boxMin[1];
        const float pz = plane[2] >= 0.0f ? boxMax[2] : boxMin[2];
        if (plane[0] * px + plane[1] * py + plane[2] * pz + plane[3] < 0.0f)
            return false;
    }
    return true;
}

} // namespace fvm
