#version 460 core

layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;

struct InstanceRecord {
    vec4 q;
    vec3 t;
    float scale;
    uint geometryId;
    uint visible;
    uint propertyId;
    uint tileId;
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

uniform mat4 uViewProj;
uniform uint uGeometryId;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;

mat3 quatToMat3(vec4 q)
{
    float x = q.x, y = q.y, z = q.z, w = q.w;
    float x2 = x + x, y2 = y + y, z2 = z + z;
    float xx = x * x2, xy = x * y2, xz = x * z2;
    float yy = y * y2, yz = y * z2, zz = z * z2;
    float wx = w * x2, wy = w * y2, wz = w * z2;
    return mat3(
        1.0 - (yy + zz), xy + wz, xz - wy,
        xy - wz, 1.0 - (xx + zz), yz + wx,
        xz + wy, yz - wx, 1.0 - (xx + yy)
    );
}

void main()
{
    uint instanceIndex = visibleIndex[geomOffset[uGeometryId] + uint(gl_InstanceID)];
    InstanceRecord inst = instances[instanceIndex];

    mat3 R = quatToMat3(inst.q);
    vec3 world = R * (aPosition * inst.scale) + inst.t;
    gl_Position = uViewProj * vec4(world, 1.0);

    vNormal = normalize(R * aNormal);
    vWorldPos = world;
    vInstanceId = instanceIndex;
}
