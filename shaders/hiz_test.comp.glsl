#version 460
#extension GL_ARB_bindless_texture : require

// Hi-Z tile test: phase 1.5 of the cull.
//
// One thread per tile. Each candidate box is projected to a screen rect; a
// mip level is chosen so that rect covers ~2x2 texels; the MAX depth over
// those texels is the farthest surface already drawn there. If the box's
// nearest corner is behind that value the whole box is hidden.
//
// Sparse scenes (wall slabs, pipe racks) need the proxy path: a single tile
// AABB is mostly empty space, so its screen rect always contains background
// (depth 1.0), the max is saturated, and nothing is ever culled. The
// converter stores up to kProxiesPerTile sub-AABBs per tile (2x2x2 split of
// the tile's instances); the tile is hidden only when EVERY non-empty proxy
// is hidden. With proxies the culler follows the actual content.
//
// Max-depth pyramid + "nearest corner behind farthest occluder" is the
// conservative form: a tile is only dropped when it cannot contribute a
// fragment anywhere in the rect. Under-culling costs draw work; over-culling
// would pop geometry, so the comparison keeps a small epsilon on the safe
// side.

struct TileRecord {
    vec4 minAabb;
    vec4 maxAabb;
    uint instanceOffset;
    uint instanceCount;
    uint pad0;
    uint pad1;
};

struct ProxyBox {
    vec4 minAabb;
    vec4 maxAabb;
};

layout(std430, binding = 0) readonly buffer Tiles {
    TileRecord tiles[];
};
layout(std430, binding = 1) writeonly buffer TileVisible {
    uint tileVisible[];
};
layout(std430, binding = 2) readonly buffer Proxies {
    ProxyBox proxies[];
};

uniform mat4 uViewProj;
uniform vec4 uFrustum[6];
uniform uint uDisableFrustum;
uniform uint uHasProxies; // 1 = the file carries per-tile proxy boxes
uniform int uLevels;      // number of populated pyramid levels
uniform vec2 uFullSize;   // level-0 size in pixels

// Sampler arrays must be indexed with constant expressions in GLSL, hence the
// unrolled chain. Eight levels cover 8K wide viewports (size / 2^7).
layout(bindless_sampler) uniform sampler2D uHiz[8];

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

// Fetch one texel of a pyramid level. The levels live in separate textures
// (depth formats cannot be image units), and GLSL requires constant sampler
// indices, hence the unrolled chain.
float hizFetch(int level, ivec2 tc)
{
    if (level == 0) return texelFetch(uHiz[0], tc, 0).r;
    if (level == 1) return texelFetch(uHiz[1], tc, 0).r;
    if (level == 2) return texelFetch(uHiz[2], tc, 0).r;
    if (level == 3) return texelFetch(uHiz[3], tc, 0).r;
    if (level == 4) return texelFetch(uHiz[4], tc, 0).r;
    if (level == 5) return texelFetch(uHiz[5], tc, 0).r;
    if (level == 6) return texelFetch(uHiz[6], tc, 0).r;
    return texelFetch(uHiz[7], tc, 0).r;
}

// True when the box may contribute a fragment: inside the frustum (unless
// frustum culling is off) and not fully behind the recorded far depth.
bool boxVisible(vec3 bmin, vec3 bmax)
{
    if (uDisableFrustum == 0u)
    {
        for (int f = 0; f < 6; ++f)
        {
            const vec4 plane = uFrustum[f];
            const vec3 p = vec3(plane.x >= 0.0 ? bmax.x : bmin.x,
                                plane.y >= 0.0 ? bmax.y : bmin.y,
                                plane.z >= 0.0 ? bmax.z : bmin.z);
            if (dot(plane, vec4(p, 1.0)) < 0.0)
                return false;
        }
    }

    vec2 mn = vec2(1e30);
    vec2 mx = vec2(-1e30);
    float zMin = 1e30;
    int behind = 0;
    for (int c = 0; c < 8; ++c)
    {
        const vec3 p = vec3((c & 1) != 0 ? bmax.x : bmin.x,
                            (c & 2) != 0 ? bmax.y : bmin.y,
                            (c & 4) != 0 ? bmax.z : bmin.z);
        const vec4 clip = uViewProj * vec4(p, 1.0);
        if (clip.w <= 1e-5)
        {
            ++behind;
            continue;
        }
        const vec2 px = (clip.xy / clip.w * 0.5 + 0.5) * uFullSize;
        mn = min(mn, px);
        mx = max(mx, px);
        zMin = min(zMin, clip.z / clip.w);
    }
    if (behind > 0)
    {
        // The camera straddles this box; its projection is not a rectangle.
        // Keep it visible rather than risk a pop.
        return true;
    }

    const vec2 ext = max(mx - mn, vec2(0.0));
    float e = max(ext.x, ext.y);
    int level = 0;
    while (e > 2.0 && level < uLevels - 1)
    {
        e *= 0.5;
        ++level;
    }

    const float scale = exp2(-float(level));
    const vec2 size = max(uFullSize * scale, vec2(1.0));
    const ivec2 t0 = ivec2(clamp(floor(mn * scale), vec2(0.0), size - 1.0));
    const ivec2 t1 = ivec2(clamp(ceil(mx * scale), vec2(0.0), size - 1.0));

    // The whole texel range the rectangle touches must be sampled. Sampling
    // only the four corners missed the middle column when the rectangle
    // spanned three texels, which under-estimated the far depth and culled
    // geometry that was visible - a hole that never recovers, because the
    // missing tile does not change the depth buffer when it sits behind
    // other geometry.
    if (t1.x - t0.x > 2 || t1.y - t0.y > 2)
        return true; // unexpectedly wide: keep the tile
    float farthest = 0.0;
    for (int j = 0; j < 3; ++j)
        for (int i = 0; i < 3; ++i)
        {
            const ivec2 tc = clamp(t0 + ivec2(i, j), ivec2(0), ivec2(size) - ivec2(1));
            farthest = max(farthest, hizFetch(level, tc));
        }

    return zMin <= farthest + 1e-6;
}

void main()
{
    const uint t = gl_GlobalInvocationID.x;
    if (t >= uint(tiles.length())) return;

    // Bit 0 = visible (every consumer tests != 0). Bits 8..15 carry the
    // number of visible proxy boxes (0..8): a cheap pixel-coverage estimate
    // the scheduler uses to down-weight tiles that are mostly hidden. The
    // no-proxy path reports 8 for a visible tile (single box = full cover).
    if (uHasProxies != 0u)
    {
        uint visibleProxies = 0u;
        for (int i = 0; i < 8; ++i)
        {
            const ProxyBox box = proxies[t * 8u + uint(i)];
            if (box.minAabb.x > box.maxAabb.x)
                continue; // empty cell (2x2x2 split did not cover it)
            if (boxVisible(box.minAabb.xyz, box.maxAabb.xyz))
                ++visibleProxies;
        }
        tileVisible[t] = visibleProxies > 0u ? (1u | (visibleProxies << 8u)) : 0u;
        return;
    }

    const TileRecord tile = tiles[t];
    tileVisible[t] = boxVisible(tile.minAabb.xyz, tile.maxAabb.xyz) ? (1u | (8u << 8u)) : 0u;
}
