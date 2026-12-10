// Per-instance transform math shared by the converter (world AABBs, tile
// buckets) and the GPU upload path (average instance centers).
//
// The convention matches the vertex shader's instance transform:
//   world = R(q) * (scale * p) + t
// with a unit quaternion q = (x, y, z, w) and R stored row-major.
#pragma once

#include "fvm_format.h"

namespace fvm {

inline void instanceRotation(const float q[4], float r[9])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    r[0] = 1.0f - 2.0f * (y * y + z * z);
    r[1] = 2.0f * (x * y - z * w);
    r[2] = 2.0f * (x * z + y * w);
    r[3] = 2.0f * (x * y + z * w);
    r[4] = 1.0f - 2.0f * (x * x + z * z);
    r[5] = 2.0f * (y * z - x * w);
    r[6] = 2.0f * (x * z - y * w);
    r[7] = 2.0f * (y * z + x * w);
    r[8] = 1.0f - 2.0f * (x * x + y * y);
}

// Transforms one local point into world space. `scale` and `t` come from the
// instance record.
inline void transformInstancePoint(const Instance& inst, const float p[3], float out[3])
{
    float r[9];
    instanceRotation(inst.q, r);
    for (int row = 0; row < 3; ++row)
    {
        out[row] = inst.t[row] + inst.scale *
            (r[row * 3 + 0] * p[0] + r[row * 3 + 1] * p[1] + r[row * 3 + 2] * p[2]);
    }
}

} // namespace fvm
