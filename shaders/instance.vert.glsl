#version 460 core

// GPU-driven vertex stage.
//
// Vertex data stays in the compressed on-disk form: positions are int16
// (quantized against the geometry AABB) and normals are 2 x int8 (oct
// encoded). Dequantization happens here, so the VBO is 8 bytes per vertex
// instead of 24 bytes of float32.
//
// The instance list is indexed through the per-geometry compact list. The
// geometry id travels in the indirect command's baseInstance field, which
// gl_BaseInstance exposes to the shader - this keeps the whole draw to a
// single glMultiDrawElementsIndirect call even with many geometries.

layout(location = 0) in vec3 aPositionQ; // int16 quantized, xyz
layout(location = 1) in vec2 aNormalQ;   // int8 oct encoded, xy

struct InstanceRecord {
    vec4 q;
    vec3 t;
    float scale;
    uint geometryId;
    uint visible;
    uint propertyId;
    uint tileId;
};

struct GeometryRecord {
    uint firstIndex;
    uint count;
    uint baseVertex;
    uint padding;
    vec3 min;
    vec3 extent;
};

layout(std430, binding = 0) readonly buffer Instances {
    InstanceRecord instances[];
};
layout(std430, binding = 1) readonly buffer Compact {
    uint visibleIndex[];
};
layout(std430, binding = 3) readonly buffer GeomOffsets {
    uint geomOffset[];
};
layout(std430, binding = 5) readonly buffer GeometryRecords {
    GeometryRecord geometryRecords[];
};
// Per-instance RGBA8 color (r in the low byte), straight from the optional
// kSectionInstanceColor section. Always bound (1 dummy entry when the file
// has no colors); reads are gated on uHasColors.
layout(std430, binding = 7) readonly buffer Colors {
    uint instanceColors[];
};
// Per-face material colors (P1, optional): range per geometry + packed RGBA8.
struct TriColorRange { uint first; uint count; };
layout(std430, binding = 8) readonly buffer TriColorRanges {
    TriColorRange triColorRanges[];
};
layout(std430, binding = 9) readonly buffer TriColors {
    uint triColors[];
};
// Shared proxy list (interaction LOD degrade), same buffer the cull pass
// fills: element 0 = count, elements 1.. = instance indices.
layout(std430, binding = 10) readonly buffer ProxyList {
    uint proxy[];
};

uniform mat4 uViewProj;
uniform bool uHasColors;
uniform bool uHasTriColors;
// 0 = proxy pass: resolve instances through the shared below-threshold
// list (the proxy command carries baseInstance = 0, so gl_BaseInstance and
// the compact-list path are meaningless there). -1 = full-geometry pass.
uniform int uProxyDraw = -1;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;
flat out vec4 vColor;
flat out uint vTriColorFirst;
flat out uint vTriColorCount;

mat3 quatToMat3(vec4 q)
{
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float x2 = x + x, y2 = y + y, z2 = z + z;
    float xx = x * x2, xy = x * y2, xz = z * x2;
    float yy = y * y2, yz = y * z2, zz = z * z2;
    float wx = w * x2, wy = w * y2, wz = w * z2;
    return mat3(
        1.0 - (yy + zz), xy + wz, xz - wy,
        xy - wz, 1.0 - (xx + zz), yz + wx,
        xz + wy, yz - wx, 1.0 - (xx + yy)
    );
}

// Octahedral decode for the z >= 0 hemisphere; the encoder mirrors this.
vec3 octDecode(vec2 e)
{
    vec3 v = vec3(e.xy, 1.0 - abs(e.x) - abs(e.y));
    if (v.z < 0.0) {
        v.xy = (1.0 - abs(v.yx)) * sign(v.xy);
    }
    return normalize(v);
}

// Exact sRGB -> linear (IEC 61966-2-1). The on-disk colors are display
// referred, as authored; lighting math must run in linear space.
vec3 srgbToLinear(vec3 c)
{
    bvec3 cutoff = lessThanEqual(c, vec3(0.04045));
    vec3 lower = c / 12.92;
    vec3 higher = pow((c + 0.055) / 1.055, vec3(2.4));
    return mix(higher, lower, vec3(cutoff));
}

void main()
{
    // baseInstance carries the geometry id (see Pipeline::upload).
    uint geometryId = uint(gl_BaseInstance);
    uint instanceIndex = uProxyDraw >= 0
        ? proxy[1u + uint(gl_InstanceID)]
        : visibleIndex[geomOffset[geometryId] + uint(gl_InstanceID)];
    InstanceRecord inst = instances[instanceIndex];

    // Both paths resolve the geometry through the instance record: for the
    // full-geometry pass inst.geometryId == geometryId == gl_BaseInstance
    // by construction, and the proxy pass has no meaningful baseInstance.
    // The proxy cube's quantized corners decode against this record's AABB
    // frame, so the one static cube becomes each instance's geometry box.
    GeometryRecord geom = geometryRecords[inst.geometryId];

    // Per-instance base color. The default matches the historical hardcoded
    // fragment base, which was already treated as linear - so files without
    // a color section render exactly as before.
    vec4 color = vec4(0.62, 0.70, 0.80, 1.0);
    if (uHasColors) {
        uint c = instanceColors[instanceIndex];
        vec4 srgb = vec4(
            float(c & 0xffu),
            float((c >> 8u) & 0xffu),
            float((c >> 16u) & 0xffu),
            float((c >> 24u) & 0xffu)) / 255.0;
        color = vec4(srgbToLinear(srgb.rgb), srgb.a);
    }
    vColor = color;
    vTriColorFirst = 0u;
    vTriColorCount = 0u;
    if (uHasTriColors && inst.geometryId < triColorRanges.length()) {
        TriColorRange r = triColorRanges[inst.geometryId];
        vTriColorFirst = r.first;
        vTriColorCount = r.count;
    }

    // Dequantize. The encoder stores n = (v - min) / extent as
    // q = round(n * 16383) - 16384 (q in [-16384, -1]), so the exact inverse
    // is v = min + (q + 16384) / 16383 * extent. The old /32767 divisor read
    // only the lower half of the AABB - one of the bugs behind the
    // scrambled faces.
    vec3 position = geom.min + (aPositionQ + 16384.0) / 16383.0 * geom.extent;
    vec3 normal = octDecode(aNormalQ / 127.0);

    mat3 R = quatToMat3(inst.q);
    vec3 world = R * (position * inst.scale) + inst.t;
    gl_Position = uViewProj * vec4(world, 1.0);

    vNormal = normalize(R * normal);
    vWorldPos = world;
    vInstanceId = instanceIndex;
}
