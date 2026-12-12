// FVM v3 - GPU-driven mesh format with a section directory.
//
// Layout:
//   [header][section directory][geometry table][positions][normals][indices]
//   [instances][property names][property ranges][property values][strings]
//
// Every bulk array lives in its own section with a fixed stride, so the file
// can be memory mapped and consumed as zero-copy views: no per-element
// parsing, no heap duplication of the instance array. The instance array has
// the exact byte layout of the GPU instance record, so it can be handed to
// glBufferData without any conversion.
#pragma once

#include "mapped_file.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fvm {

constexpr uint32_t kMagic = 0x334D5646; // 'FVM3'
constexpr uint16_t kVersion = 3;

enum SectionKind : uint32_t
{
    kSectionGeometryTable = 1,
    kSectionPositions = 2,
    kSectionNormals = 3,
    kSectionIndices = 4,
    kSectionInstances = 5,
    kSectionPropertyNames = 6,
    kSectionPropertyRanges = 7,
    kSectionPropertyValues = 8,
    kSectionStrings = 9,
    kSectionTileTable = 10,
    kSectionInstanceColor = 11,
    kSectionOcclusionProxy = 12,
    // Per-geometry edge index ranges (first, count) for the "shaded with
    // edges" overlay. Count is the number of uint32 indices (2 per edge).
    kSectionEdgeRanges = 13,
    // Edge index pairs (local vertex indices), concatenated per geometry.
    kSectionEdgeIndices = 14,
    // Per-geometry range into kSectionTriColors (one RGBA8 per triangle).
    // Section payload: EdgeRange[geometryCount] (reused as {first,count}).
    kSectionTriColorRanges = 15,
    // Section payload: uint32 RGBA8 colors, one per triangle.
    kSectionTriColors = 16,
    // Optional explicit scene graph: SceneNode records + name blob +
    // per-instance node ids.
    kSectionSceneNodes = 17,
    // Optional per-vertex texture coordinates (float32, 2 per vertex).
    // Ranges parallel the geometry table ({first,count} in floats), like edges.
    kSectionUvRanges = 18,
    kSectionUvs = 19,
    // Optional material table (MaterialRecord per material). The geometry ->
    // material mapping lives in GeometryEntry (pad0).
    kSectionMaterialTable = 20,
    // Optional texture table (TextureRecord per texture) + embedded pixels
    // (RGBA8 rows, tightly packed). MaterialRecord.textureId indexes it;
    // textureId 0 means "no texture".
    kSectionTextureTable = 21,
    kSectionTextureData = 22,
};

// Header.flags bits. The converter writes them; the viewer reads them to
// decide rendering state (backface culling, vertex colors) instead of
// guessing from content.
enum HeaderFlags : uint16_t
{
    // Triangle winding was unified against the shading normals during
    // conversion. Backface culling is safe UNLESS the scene also has
    // mirrored instances (a negative scale flips winding per instance).
    kFlagWindingUnified = 0x1,
    // Scene contains mirrored instances (negative determinant folded into a
    // negative scale). Culling must stay off: their screen-space winding is
    // flipped relative to the shared geometry.
    kFlagHasMirrored = 0x2,
    // The kSectionInstanceColor section is present.
    kFlagHasColors = 0x4,
    // Every geometry is watertight (closed manifold). Backface culling is
    // safe for such a model even when single-sided geometry would otherwise
    // forbid it.
    kFlagAllClosed = 0x8,
};

struct Header
{
    uint32_t magic = kMagic;
    uint16_t version = kVersion;
    uint16_t flags = 0;
    uint32_t sectionCount = 0;
    uint32_t geometryCount = 0;
    uint32_t instanceCount = 0;
    uint32_t propertyCount = 0;
    float min[3] = {0, 0, 0};
    float max[3] = {0, 0, 0};
    uint64_t sectionDirOffset = 0;
    uint64_t reserved = 0;
};

// Canonical instance layout. Mirrors the GPU instance record byte for byte
// (std430: vec4 q, vec3 t, float scale, 4 x uint).
struct alignas(16) Instance
{
    float q[4] = {0, 0, 0, 1};
    float t[3] = {0, 0, 0};
    float scale = 1.0f;
    uint32_t geometryId = 0;
    uint32_t visible = 1;
    uint32_t propertyId = 0;
    uint32_t tileId = 0;
};
static_assert(sizeof(Instance) == 48, "instance record must stay 48 bytes");

// Per-tile spatial record: 48 bytes on disk and on the GPU, no padding (all
// members are 4-byte multiples, so std430 keeps the array stride at 48).
//
// The AABB is expanded by the world-space half-diagonal of every instance
// inside the tile at conversion time, so a tile that fails a frustum plane
// test cannot contain any visible geometry. Tiles hold a contiguous range of
// the instance array: the converter sorts instances into Morton order before
// chunking them, which is what makes whole-tile culling pay off.
struct TileRecord
{
    float minAabb[4] = {0, 0, 0, 0}; // w unused, keeps the vec4 GPU layout
    float maxAabb[4] = {0, 0, 0, 0};
    uint32_t instanceOffset = 0;
    uint32_t instanceCount = 0;
    uint32_t pad0 = 0;
    uint32_t pad1 = 0;
};
static_assert(sizeof(TileRecord) == 48, "tile record must stay 48 bytes");

// Optional scene graph (section kSectionSceneNodes). Source-explicit node ids.
struct SceneNodeRecord
{
    int32_t parent = -1;
    uint32_t nameOffset = 0;
    uint32_t nameLen = 0;
    // Source element type (ufbx_element_type for FBX sources; 0 = unknown).
    uint32_t sourceType = 0;
    // Unique id of the source element this node came from (ufbx element id for
    // FBX sources; 0 when the source has no id). Persisted so a viewer can map
    // a node back to the authoring file instead of re-deriving it from paths.
    uint64_t sourceId = 0;
    // Source node local transform (relative to the parent node), copied from
    // ufbx_node.local_transform. Identity when the source has no transform.
    // Kept for hierarchy inspection; instances already carry world transforms.
    float translation[3] = {0, 0, 0};
    float scale[3] = {1, 1, 1};
    float rotation[4] = {0, 0, 0, 1}; // quaternion x, y, z, w
};
static_assert(sizeof(SceneNodeRecord) == 64, "scene node record must stay 64 bytes");

struct SceneNodeSectionHeader
{
    uint32_t nodeCount = 0;
    uint32_t namesBytes = 0;
    uint32_t instanceCount = 0;
    uint32_t reserved = 0;
};

// Per-tile occlusion proxy. A tile's single AABB over-covers: for a sparse
// wall or pipe rack most of the box is empty space, so a screen-space
// occlusion test against the AABB always sees "background" and can never
// cull. Splitting the tile's instances into a 2x2x2 grid of sub-AABBs gives
// the culler geometry that hugs the actual content: the tile is hidden only
// when every non-empty proxy is hidden.
//
// 8 proxies per tile, 32 bytes each (vec4 min / vec4 max for clean std430
// addressing). Empty cells keep min > max and are skipped by the shader.
// (A 4x4x4 = 64-cell variant was measured on S1_Combined: identical drawn
// triangles and fps, because the per-instance AABBs already span several
// cells, so the tighter grid never isolates hidden content. Kept at 8.)
constexpr uint32_t kProxiesPerTile = 8;

struct ProxyBox
{
    float min[4] = {1e30f, 1e30f, 1e30f, 1e30f};
    float max[4] = {-1e30f, -1e30f, -1e30f, -1e30f};
};
static_assert(sizeof(ProxyBox) == 32, "proxy box must stay 32 bytes");

// Per-geometry edge range into the global edge-index pool. Each edge is 2
// uint32 local vertex indices (LINES). Optional section; absent => no edges.
struct EdgeRange
{
    uint32_t first = 0; // index into the global edge-index array (uint32 elements)
    uint32_t count = 0; // number of uint32 indices (2 per edge)
};
static_assert(sizeof(EdgeRange) == 8, "edge range must stay 8 bytes");

// Minimal material record (optional section kSectionMaterialTable): the first
// step of the texture pipeline. No texture data is stored yet - textureId
// indexes a future texture table, baseColor is the fallback shading color.
struct MaterialRecord
{
    float baseColor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t textureId = 0; // index into the texture table; 0 = none
    uint32_t uvSet = 0;     // which UV set the sampler uses
    uint32_t flags = 0;
    // Normal map, an index into the same texture table (0 = none). Sampled
    // with the material UV transform and used to perturb the shading normal.
    uint32_t normalTextureId = 0;
    // Per-texture UV transform: uv' = uv * uvScale + uvOffset (tiling /
    // atlas sub-rect). Identity by default.
    float uvOffset[2] = {0.0f, 0.0f};
    float uvScale[2] = {1.0f, 1.0f};
};
static_assert(sizeof(MaterialRecord) == 48, "material record must stay 48 bytes");

// Texture descriptor (optional section kSectionTextureTable). Pixels live in
// kSectionTextureData as tightly packed RGBA8 rows (top-left origin). Entry 0
// is reserved as "no texture" so MaterialRecord.textureId 0 stays meaningful.
struct TextureRecord
{
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t dataOffset = 0; // byte offset into the texture data section
    uint32_t dataBytes = 0;  // stored bytes (RGBA8: w*h*4; zlib: compressed size)
    // 0 = raw RGBA8 rows, 1 = zlib-compressed RGBA8 (inflates to w*h*4),
    // 2 = BC1/S3TC sRGB blocks (8 B per 4x4), 3 = BC7/BPTC sRGB blocks
    // (16 B per 4x4).
    uint32_t format = 0;
    // Bit 0: the source RGBA8 had at least one texel with alpha < 255. Needed
    // for compressed formats whose alpha cannot be scanned cheaply (BC7 has
    // mode-dependent alpha; BC1 has 1-bit alpha) - the transparency
    // classification in the viewer reads it instead of guessing.
    uint32_t flags = 0;
    uint32_t reserved[2] = {0, 0};
};
static_assert(sizeof(TextureRecord) == 32, "texture record must stay 32 bytes");

// Read-only view of one geometry, pointing straight into the mapped file.
struct GeometryView
{
    std::string_view name;
    const int16_t* positions = nullptr; // 3 components per vertex
    size_t positionCount = 0;
    const int8_t* normals = nullptr;    // 2 oct-encoded components per vertex
    size_t normalCount = 0;
    const uint32_t* indices = nullptr;
    size_t indexCount = 0;
    // Optional feature-edge index pairs (2 u32 per edge, local to this
    // geometry's vertex slice). Null when the file has no edge section.
    const uint32_t* edges = nullptr;
    size_t edgeCount = 0;
    // Optional texture coordinates (2 float per vertex) and the material this
    // geometry uses (index into Model::materialData; 0 = default material).
    // Both absent/zero for files written before the UV/material sections.
    const float* uvs = nullptr;
    size_t uvCount = 0;
    uint32_t materialId = 0;
    float min[3] = {0, 0, 0};
    float extent[3] = {1, 1, 1};
};

// Flat property store: names, key/value pairs and the string pool are all
// views into the mapped file. No per-property hash map is materialised.
class PropertyStore
{
public:
    struct Value
    {
        std::string_view key;
        std::string_view value;
    };

    std::string_view name(uint32_t propertyId) const;
    size_t valueCount(uint32_t propertyId) const;
    Value value(uint32_t propertyId, size_t index) const;
    bool find(uint32_t propertyId, std::string_view key, std::string_view* out) const;

    // Internal, filled in by Model::open.
    const char* _strings = nullptr;
    size_t _stringSize = 0;
    const uint32_t* _nameTable = nullptr;  // 2 u32 per property: offset, length
    const uint32_t* _rangeTable = nullptr; // 2 u32 per property: valueCount, valueOffset
    const uint32_t* _valueTable = nullptr; // 4 u32 per value: keyOff, keyLen, valOff, valLen
    size_t _propertyCount = 0;
};

// Memory-mapped read-only model.
class Model
{
public:
    bool open(const std::string& path, std::string* error = nullptr);
    void close();
    bool valid() const { return _file.valid(); }

    const Header& header() const { return _header; }
    size_t geometryCount() const { return _header.geometryCount; }
    size_t instanceCount() const { return _header.instanceCount; }
    size_t propertyCount() const { return _header.propertyCount; }

    GeometryView geometry(size_t index) const;
    const Instance* instanceData() const { return _instances; }
    const PropertyStore& properties() const { return _properties; }
    // Spatial tile table (empty for files written before the tile section
    // existed; the viewer then falls back to thread-per-instance culling).
    size_t tileCount() const { return _tileCount; }
    const TileRecord* tileData() const { return _tiles; }
    // Optional per-tile occlusion proxies (kProxiesPerTile per tile, in tile
    // order). Null for files written before the section existed; the culler
    // then falls back to the tile AABB.
    size_t proxyCount() const { return _proxyCount; }
    const ProxyBox* proxyData() const { return _proxies; }
    bool hasProxies() const { return _proxies && _proxyCount > 0; }
    // Per-instance RGBA8 color (uint32 per instance, r in the low byte),
    // aligned with the FINAL instance order after tiling. Null for files
    // without the color section.
    const uint32_t* colorData() const { return _colors; }
    // True only when the section exists AND matches the instance count; a
    // mismatched color section is treated as absent rather than failing the
    // whole load.
    bool hasColors() const { return _colors && _colorCount == _header.instanceCount; }
    // Optional scene graph (kind 17)
    const SceneNodeRecord* sceneNodes() const { return _sceneNodes; }
    uint32_t sceneNodeCount() const { return _sceneNodeCount; }
    const char* sceneNodeNames() const { return _sceneNodeNames; }
    uint32_t sceneNodeNamesBytes() const { return _sceneNodeNamesBytes; }
    const int32_t* instanceNodeIds() const { return _instanceNodeIds; }
    bool hasSceneNodes() const { return _sceneNodes && _sceneNodeCount > 0; }
    size_t fileSize() const { return _file.size(); }

    // Optional edge overlay (shaded-with-edges). Ranges parallel the geometry
    // table; indices are local vertex indices (2 per edge, LINES).
    const EdgeRange* edgeRanges() const { return _edgeRanges; }
    const uint32_t* edgeIndices() const { return _edgeIndices; }
    size_t edgeIndexCount() const { return _edgeIndexCount; }
    // Whole-blob aliases used by the GPU upload paths: the edge index pool is
    // one contiguous uint32 array regardless of the per-geometry ranges.
    const uint32_t* edgesBase() const { return _edgeIndices; }
    size_t edgeBytes() const { return _edgeIndexCount * sizeof(uint32_t); }
    bool hasEdges() const
    {
        return _edgeRanges && _edgeIndices && _edgeRangeCount == _header.geometryCount;
    }

    // Optional per-face material colors (one RGBA8 per triangle).
    const EdgeRange* triColorRanges() const { return _triColorRanges; }
    const uint32_t* triColors() const { return _triColors; }
    size_t triColorCount() const { return _triColorCount; }
    bool hasTriColors() const
    {
        return _triColorRanges && _triColors && _triColorRangeCount == _header.geometryCount;
    }

    // Optional texture coordinates (texture pipeline, first step). Ranges
    // parallel the geometry table and count floats (2 per vertex).
    const EdgeRange* uvRanges() const { return _uvRanges; }
    const float* uvData() const { return _uvs; }
    size_t uvFloatCount() const { return _uvCount; }
    bool hasUvs() const
    {
        return _uvRanges && _uvs && _uvRangeCount == _header.geometryCount;
    }
    // Optional material table (MaterialRecord per material).
    const MaterialRecord* materialData() const { return _materials; }
    size_t materialCount() const { return _materialCount; }
    // Optional texture table + embedded RGBA8 pixels.
    const TextureRecord* textureData() const { return _textures; }
    size_t textureCount() const { return _textureCount; }
    const uint8_t* texturePixels() const { return _texturePixels; }
    size_t texturePixelBytes() const { return _texturePixelBytes; }
    bool hasTextures() const { return _textures && _texturePixels && _textureCount > 0; }

    // Zero-copy views of the bulk arrays. The pointers point straight into
    // the mapped file; the byte counts describe the whole section.
    const int16_t* positionsBase() const { return _positions; }
    const int8_t* normalsBase() const { return _normals; }
    const uint32_t* indicesBase() const { return _indices; }
    size_t positionBytes() const { return _positionBytes; }
    size_t normalBytes() const { return _normalBytes; }
    size_t indexBytes() const { return _indexBytes; }
    size_t instanceBytes() const { return _instanceBytes; }

private:
    MappedFile _file;
    Header _header;
    const Instance* _instances = nullptr;
    const TileRecord* _tiles = nullptr;
    size_t _tileCount = 0;
    const ProxyBox* _proxies = nullptr;
    size_t _proxyCount = 0;
    const uint32_t* _colors = nullptr;
    size_t _colorCount = 0;
    const SceneNodeRecord* _sceneNodes = nullptr;
    uint32_t _sceneNodeCount = 0;
    const char* _sceneNodeNames = nullptr;
    uint32_t _sceneNodeNamesBytes = 0;
    const int32_t* _instanceNodeIds = nullptr;
    // Geometry table entries are an implementation detail of the format; the
    // reader casts this back to the on-disk record type.
    const uint8_t* _geometryTable = nullptr;
    const int16_t* _positions = nullptr;
    const int8_t* _normals = nullptr;
    const uint32_t* _indices = nullptr;
    size_t _positionBytes = 0;
    size_t _normalBytes = 0;
    size_t _indexBytes = 0;
    size_t _instanceBytes = 0;
    const EdgeRange* _edgeRanges = nullptr;
    size_t _edgeRangeCount = 0;
    const uint32_t* _edgeIndices = nullptr;
    size_t _edgeIndexCount = 0;
    const EdgeRange* _triColorRanges = nullptr;
    size_t _triColorRangeCount = 0;
    const uint32_t* _triColors = nullptr;
    size_t _triColorCount = 0;
    const EdgeRange* _uvRanges = nullptr;
    size_t _uvRangeCount = 0;
    const float* _uvs = nullptr;
    size_t _uvCount = 0; // floats (2 per vertex)
    const MaterialRecord* _materials = nullptr;
    size_t _materialCount = 0;
    const TextureRecord* _textures = nullptr;
    size_t _textureCount = 0;
    const uint8_t* _texturePixels = nullptr;
    size_t _texturePixelBytes = 0;
    PropertyStore _properties;
};

// ---------------------------------------------------------------------------
// Builder side
// ---------------------------------------------------------------------------

struct GeometryBuild
{
    std::string name;
    std::vector<int16_t> positions; // 3 per vertex, quantized
    std::vector<int8_t> normals;   // 2 per vertex, oct-encoded
    std::vector<uint32_t> indices;
    std::vector<uint32_t> triColors; // RGBA8 per triangle (optional)
    // Feature-edge index pairs (2 local vertex indices per edge). Build-time
    // only: writeModel flattens this into ModelBuild::edgeRanges/edgeIndices.
    std::vector<uint32_t> edges;
    // Optional texture coordinates, 2 floats per vertex. writeModel derives
    // the on-disk UV ranges from these sizes.
    std::vector<float> uvs;
    float min[3] = {0, 0, 0};
    float extent[3] = {1, 1, 1};
    int32_t materialIndex = -1; // source material index (converter only, not serialized)
    bool closed = false;       // watertight mesh (converter only, drives a header flag)
    uint32_t materialId = 0;    // serialized into GeometryEntry.pad0
};
 
struct PropertyBuild
{
    std::string name;
    std::vector<std::pair<std::string, std::string>> values;
};

struct ModelBuild
{
    Header header;
    std::vector<GeometryBuild> geometries;
    std::vector<Instance> instances;
    // RGBA8 per instance (uint32, r low byte), aligned with the FINAL
    // instance order - the converter must reorder this array together with
    // instances during tiling. Empty = no color section.
    std::vector<uint32_t> colors;
    std::vector<PropertyBuild> properties;
    std::vector<TileRecord> tiles;
    // tiles.size() * kProxiesPerTile, empty when the file has no proxies.
    std::vector<ProxyBox> proxies;
    // Optional edge overlay (per-geometry ranges + global index pairs).
    // edgeRanges.size() must equal geometries.size() when non-empty.
    std::vector<EdgeRange> edgeRanges;
    std::vector<uint32_t> edgeIndices; // pairs of local vertex indices
    // Optional per-face material colors (one RGBA8 per triangle).
    std::vector<EdgeRange> triColorRanges; // {first,count} per geometry
    std::vector<uint32_t> triColors;       // per-triangle RGBA8
    // Optional explicit scene graph (source-exported). instanceNodeIds size == instances.size() or empty.
    std::vector<SceneNodeRecord> sceneNodes;
    std::string sceneNodeNames;
    std::vector<int32_t> instanceNodeIds;
    // Optional material table (texture pipeline, first step).
    std::vector<MaterialRecord> materials;
    // Optional texture table + embedded RGBA8 pixels. Entry 0 should be a
    // placeholder ("no texture"); texture data offsets are relative to the
    // texture data section start.
    std::vector<TextureRecord> textures;
    std::vector<uint8_t> textureData;
};

// Streams the model to disk section by section (never builds a full copy of
// the file in memory).
bool writeModel(const std::string& path, const ModelBuild& build, std::string* error = nullptr);

} // namespace fvm
