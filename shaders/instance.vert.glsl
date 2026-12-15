#version 460 core
#extension GL_NV_gpu_shader5 : require
#extension GL_NV_shader_buffer_load : require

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
// Per-vertex texture coordinates (texture pipeline). The attribute is absent
// on VAOs without a UV buffer (proxy/pick), where it reads as (0,0).
layout(location = 9) in vec2 aUv;
// Per-instance gather attributes (divisor 1). Only read when
// uUseInstanceAttributes != 0; the proxy and pick VAOs do not provide them.
layout(location = 2) in vec4 iQ;
layout(location = 3) in vec3 iT;
layout(location = 4) in float iScale;
layout(location = 5) in uint iGeomId;
layout(location = 6) in uint iInstanceIndex;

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
    uint materialId; // was padding: material table index (0 = default)
    vec3 min;
    vec3 extent;
};

// Optional material table (texture pipeline, first step). baseColor is
// authored sRGB like the instance colors. Always bound (one default entry).
struct MaterialRecord {
    vec4 baseColor;
    uint textureId;
    uint uvSet;
    uint flags;
    uint normalTextureId;
    vec2 uvOffset;
    vec2 uvScale;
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
// Virtualized instance residency (scheme 1): page table maps instance chunk -> resident slot.
// When uChunkCount==0 residency is disabled and indexing is direct.
layout(std430, binding = 12) readonly buffer PageTable {
    int chunkSlot[];
};
// Material table, indexed by GeometryRecord.materialId (0 = default).
layout(std430, binding = 14) readonly buffer Materials {
    MaterialRecord materials[];
};
// Bindless buffer pointers (NV_shader_buffer_load).
uniform uint* uInstancePtr;
uniform int*  uPageTablePtr;
uniform uint  uUseBindlessBuffers;

uniform mat4 uViewProj;
// Shadow pass (see the depth pass in Pipeline::render): rasterize from the
// light with the same gathered instances. uShadowPass = 1 switches
// gl_Position to the light-space clip position.
uniform mat4 uLightViewProj;
uniform int uShadowPass;
uniform vec2 uJitterNdc; // TAA subpixel jitter (NDC)
uniform mat4 uPrevViewProj;
uniform bool uHasColors;
uniform bool uHasTriColors;
uniform bool uHasMaterials; // material table has real entries (not just default)
// 0 = proxy pass: resolve instances through the shared below-threshold
// list (the proxy command carries baseInstance = 0, so gl_BaseInstance and
// the compact-list path are meaningless there). -1 = full-geometry pass.
uniform int uProxyDraw = -1;
uniform uint uChunkSize;
uniform uint uChunkCount;
// 1 = read the gathered per-instance attributes (main triangle/edge draws);
// 0 = old compact-list/proxy path (proxy cube and pick).
uniform int uUseInstanceAttributes = 0;
// Per-fragment surface parameters: the GPU-driven path feeds these from the
// global PBR overrides (uniforms shared with the fragment stage); the
// baseline path (direct.vert) feeds per-face baked values instead.
uniform float uRoughness;
uniform float uMetalness;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;
flat out vec4 vColor;
flat out uint vTriColorFirst;
flat out uint vTriColorCount;
out vec2 vUv;
flat out uint vTextureId;   // 0 = no texture (material default)
flat out uint vTexturePool; // which texture array: 0 = RGBA8, 1 = compressed
flat out uint vNormalTextureId; // normal map entry (0 = none)
out vec4 vClip;
out vec4 vPrevClip;
flat out float vRoughness;
flat out float vMetalness;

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

InstanceRecord loadInst(uint idx) {
    if (uUseBindlessBuffers != 0u) {
        uint b = idx * 12u; // 48 bytes / 4
        InstanceRecord r;
        r.q = vec4(uintBitsToFloat(uInstancePtr[b+0u]), uintBitsToFloat(uInstancePtr[b+1u]),
                   uintBitsToFloat(uInstancePtr[b+2u]), uintBitsToFloat(uInstancePtr[b+3u]));
        r.t = vec3(uintBitsToFloat(uInstancePtr[b+4u]), uintBitsToFloat(uInstancePtr[b+5u]),
                   uintBitsToFloat(uInstancePtr[b+6u]));
        r.scale = uintBitsToFloat(uInstancePtr[b+7u]);
        r.geometryId = uInstancePtr[b+8u];
        r.visible    = uInstancePtr[b+9u];
        r.propertyId = uInstancePtr[b+10u];
        r.tileId     = uInstancePtr[b+11u];
        return r;
    }
    return instances[idx];
}
int loadPageSlot(uint c) {
    if (uUseBindlessBuffers != 0u) return uPageTablePtr[c];
    return chunkSlot[c];
}
void main()
{
    InstanceRecord inst;
    uint instanceIndex;
    if (uUseInstanceAttributes != 0) {
        // Gathered per-instance attributes: the instance record is fetched
        // once per instance by the vertex-fetch unit, not per vertex.
        inst.q = iQ;
        inst.t = iT;
        inst.scale = iScale;
        inst.geometryId = iGeomId;
        inst.visible = 1u;
        // Not carried by the compact gather record: the draw path never
        // reads them (property lookups use instanceIndex on the CPU).
        inst.propertyId = 0u;
        inst.tileId = 0u;
        instanceIndex = iInstanceIndex;
    } else {
        // Old path: baseInstance carries the geometry id; the compact list
        // (or the proxy list) resolves the logical instance, then the chunk
        // page table resolves the resident pool slot.
        const uint geometryId = uint(gl_BaseInstance);
        instanceIndex = uProxyDraw >= 0
            ? proxy[1u + uint(gl_InstanceID)]
            : visibleIndex[geomOffset[geometryId] + uint(gl_InstanceID)];
        uint fetchIndex = instanceIndex;
        if (uChunkCount > 0u) {
            uint chunk = instanceIndex / uChunkSize;
            uint local = instanceIndex - chunk * uChunkSize;
            int slot = (chunk < uChunkCount) ? loadPageSlot(chunk) : -1;
            if (slot < 0) {
                gl_Position = vec4(2.0, 2.0, 2.0, 1.0); // culled/missing chunk fallback
                vNormal = vec3(0.0,0.0,1.0); vWorldPos = vec3(0.0); vInstanceId = instanceIndex; vColor = vec4(0.0); vClip = vec4(0.0); vPrevClip = vec4(0.0); vRoughness = uRoughness; vMetalness = uMetalness;
                vUv = vec2(0.0); vTextureId = 0u; vTexturePool = 0u; vTriColorFirst = 0u; vTriColorCount = 0u;
                return;
            }
            fetchIndex = uint(slot) * uChunkSize + local;
        }
        inst = loadInst(fetchIndex);
    }

    // Both paths resolve the geometry through the instance record: for the
    // full-geometry pass inst.geometryId == geometryId == gl_BaseInstance
    // by construction, and the proxy pass has no meaningful baseInstance.
    // The proxy cube's quantized corners decode against this record's AABB
    // frame, so the one static cube becomes each instance's geometry box.
    GeometryRecord geom = geometryRecords[inst.geometryId];

    // Per-instance base color. The default matches the historical hardcoded
    // fragment base, which was already treated as linear - so files without
    // a color section render exactly as before. Alpha is resolved as
    // instanceAlpha * materialAlpha: the material table overrides the RGB
    // but must not discard an instance-authored transparency (a geometry
    // shared by a translucent node and an opaque one keeps both).
    vec4 color = vec4(0.62, 0.70, 0.80, 1.0);
    float instanceAlpha = 1.0;
    if (uHasColors) {
        uint c = instanceColors[instanceIndex];
        vec4 srgb = vec4(
            float(c & 0xffu),
            float((c >> 8u) & 0xffu),
            float((c >> 16u) & 0xffu),
            float((c >> 24u) & 0xffu)) / 255.0;
        instanceAlpha = srgb.a;
        color = vec4(srgbToLinear(srgb.rgb), srgb.a);
    }
    // Material base color overrides the instance color when the geometry
    // references a real material (id 0 is the default => instance color).
    // Tri-color ranges resolve FIRST: when the geometry carries per-face
    // colors, the material table entry is derived from triColors[0] by the
    // converter (the same authored alpha), so the fragment stage multiplies
    // the per-face alpha itself and the vertex alpha must NOT include the
    // material alpha as well (0.5 * 0.5 = 0.25 double-count).
    vTriColorFirst = 0u;
    vTriColorCount = 0u;
    if (uHasTriColors && inst.geometryId < triColorRanges.length()) {
        TriColorRange r = triColorRanges[inst.geometryId];
        vTriColorFirst = r.first;
        vTriColorCount = r.count;
    }
    vTextureId = 0u;
    vTexturePool = 0u;
    vNormalTextureId = 0u;
    vUv = aUv;
    if (uHasMaterials && geom.materialId > 0u && geom.materialId < materials.length()) {
        MaterialRecord mat = materials[geom.materialId];
        const float materialAlpha = vTriColorCount > 0u ? 1.0 : mat.baseColor.a;
        color = vec4(srgbToLinear(mat.baseColor.rgb), instanceAlpha * materialAlpha);
        vTextureId = mat.textureId;
        vNormalTextureId = mat.normalTextureId;
        // flags bit 0 selects the texture array (0 = RGBA8, 1 = compressed).
        vTexturePool = mat.flags & 1u;
        // Per-texture UV transform (tiling / atlas sub-rect).
        vUv = aUv * mat.uvScale + mat.uvOffset;
    }
    // Proxy boxes have no UV attribute and only 12 cube primitives; keep them
    // on their flat color (no texture, no per-face color).
    if (uProxyDraw >= 0) { vTextureId = 0u; vTexturePool = 0u; vTriColorCount = 0u; }
    vColor = color;
    vRoughness = uRoughness;
    vMetalness = uMetalness;

    // Dequantize. The encoder stores n = (v - min) / extent as
    // q = round(n * 16383) - 16384 (q in [-16384, -1]), so the exact inverse
    // is v = min + (q + 16384) / 16383 * extent. The old /32767 divisor read
    // only the lower half of the AABB - one of the bugs behind the
    // scrambled faces.
    vec3 position = geom.min + (aPositionQ + 16384.0) / 16383.0 * geom.extent;
    vec3 normal = octDecode(aNormalQ / 127.0);

    mat3 R = quatToMat3(inst.q);
    vec3 world = R * (position * inst.scale) + inst.t;
    vec4 clip = uViewProj * vec4(world, 1.0);
    clip.xy += uJitterNdc * clip.w;
    // Shadow pass: the same gathered instances are rasterized from the light
    // into a depth-only target (uShadowPass = 1), so one command buffer and
    // VAO serve both passes.
    gl_Position = (uShadowPass != 0) ? uLightViewProj * vec4(world, 1.0) : clip;

    vNormal = normalize(R * normal);
    vWorldPos = world;
    vInstanceId = instanceIndex;
    vClip = clip;
    vPrevClip = uPrevViewProj * vec4(world, 1.0);
}
