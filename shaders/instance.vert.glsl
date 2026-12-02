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

uniform mat4 uViewProj;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;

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

void main()
{
    // baseInstance carries the geometry id (see Pipeline::upload).
    uint geometryId = uint(gl_BaseInstance);
    uint instanceIndex = visibleIndex[geomOffset[geometryId] + uint(gl_InstanceID)];
    InstanceRecord inst = instances[instanceIndex];

    GeometryRecord geom = geometryRecords[geometryId];

    // Dequantize: position = min + (q + 16384) / 32767 * extent
    vec3 position = geom.min + (aPositionQ + 16384.0) / 32767.0 * geom.extent;
    vec3 normal = octDecode(aNormalQ / 127.0);

    mat3 R = quatToMat3(inst.q);
    vec3 world = R * (position * inst.scale) + inst.t;
    gl_Position = uViewProj * vec4(world, 1.0);

    vNormal = normalize(R * normal);
    vWorldPos = world;
    vInstanceId = instanceIndex;
}
