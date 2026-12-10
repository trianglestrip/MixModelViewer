#include "fvm_format.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace fvm {
namespace {

// --- little endian primitives -----------------------------------------------
//
// The on-disk layout is serialised field by field on purpose: a raw memcpy of
// the Header struct would bake in compiler padding, and any change of member
// order or type would silently shift every section in the file.

void appendU8(std::vector<uint8_t>* out, uint8_t value)
{
    out->push_back(value);
}

void appendU16(std::vector<uint8_t>* out, uint16_t value)
{
    out->push_back(static_cast<uint8_t>(value & 0xFF));
    out->push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void appendU32(std::vector<uint8_t>* out, uint32_t value)
{
    for (int i = 0; i < 4; ++i)
        out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
}

void appendU64(std::vector<uint8_t>* out, uint64_t value)
{
    for (int i = 0; i < 8; ++i)
        out->push_back(static_cast<uint8_t>((value >> (8 * i)) & 0xFF));
}

void appendF32(std::vector<uint8_t>* out, float value)
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    appendU32(out, bits);
}

void appendBytes(std::vector<uint8_t>* out, const void* data, size_t bytes)
{
    if (bytes == 0) return;
    const uint8_t* p = static_cast<const uint8_t*>(data);
    out->insert(out->end(), p, p + bytes);
}

uint16_t readU16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0]) | static_cast<uint16_t>(p[1] << 8);
}

uint32_t readU32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t readU64(const uint8_t* p)
{
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i)
        value |= static_cast<uint64_t>(p[i]) << (8 * i);
    return value;
}

float readF32(const uint8_t* p)
{
    const uint32_t bits = readU32(p);
    float value = 0.0f;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

struct SectionEntry
{
    uint32_t kind = 0;
    uint32_t stride = 0;
    uint64_t offset = 0;
    uint64_t size = 0;
    uint64_t count = 0;
};

// Per-geometry descriptor stored in the geometry table section.
// Every member is 4 bytes wide, so the struct has no padding and its in-memory
// layout equals the on-disk layout.
struct GeometryEntry
{
    uint32_t nameOffset = 0;
    uint32_t nameLength = 0;
    uint32_t vertexOffset = 0; // in vertices
    uint32_t vertexCount = 0;
    uint32_t indexOffset = 0; // in indices
    uint32_t indexCount = 0;
    uint32_t pad0 = 0;
    uint32_t pad1 = 0;
    float min[3] = {0, 0, 0};
    float extent[3] = {1, 1, 1};
};
static_assert(sizeof(GeometryEntry) == 56, "geometry entry must stay 56 bytes");

// Fixed on-disk sizes. These are protocol constants: the header and the
// section directory are serialised field by field, so their byte count does
// not depend on the compiler's struct layout.
constexpr size_t kHeaderBytes = 64;
constexpr size_t kSectionEntryBytes = 32;

void encodeHeader(std::vector<uint8_t>* out, const Header& header)
{
    appendU32(out, header.magic);
    appendU16(out, header.version);
    appendU16(out, header.flags);
    appendU32(out, header.sectionCount);
    appendU32(out, header.geometryCount);
    appendU32(out, header.instanceCount);
    appendU32(out, header.propertyCount);
    for (int c = 0; c < 3; ++c) appendF32(out, header.min[c]);
    for (int c = 0; c < 3; ++c) appendF32(out, header.max[c]);
    appendU64(out, header.sectionDirOffset);
    appendU64(out, header.reserved);
}

void decodeHeader(const uint8_t* data, Header* header)
{
    header->magic = readU32(data + 0);
    header->version = readU16(data + 4);
    header->flags = readU16(data + 6);
    header->sectionCount = readU32(data + 8);
    header->geometryCount = readU32(data + 12);
    header->instanceCount = readU32(data + 16);
    header->propertyCount = readU32(data + 20);
    for (int c = 0; c < 3; ++c) header->min[c] = readF32(data + 24 + 4 * c);
    for (int c = 0; c < 3; ++c) header->max[c] = readF32(data + 36 + 4 * c);
    header->sectionDirOffset = readU64(data + 48);
    header->reserved = readU64(data + 56);
}

void encodeSectionEntry(std::vector<uint8_t>* out, const SectionEntry& entry)
{
    appendU32(out, entry.kind);
    appendU32(out, entry.stride);
    appendU64(out, entry.offset);
    appendU64(out, entry.size);
    appendU64(out, entry.count);
}

void decodeSectionEntry(const uint8_t* data, SectionEntry* entry)
{
    entry->kind = readU32(data + 0);
    entry->stride = readU32(data + 4);
    entry->offset = readU64(data + 8);
    entry->size = readU64(data + 16);
    entry->count = readU64(data + 24);
}

} // namespace

// ---------------------------------------------------------------------------
// PropertyStore
// ---------------------------------------------------------------------------

std::string_view PropertyStore::name(uint32_t propertyId) const
{
    if (!_nameTable || propertyId >= _propertyCount) return {};
    const uint32_t offset = _nameTable[propertyId * 2 + 0];
    const uint32_t length = _nameTable[propertyId * 2 + 1];
    // Subtraction form: uint32 offset+length wraps for malformed tables.
    if (!_strings || offset > _stringSize || length > _stringSize - offset) return {};
    return std::string_view(_strings + offset, length);
}

size_t PropertyStore::valueCount(uint32_t propertyId) const
{
    if (!_rangeTable || propertyId >= _propertyCount) return 0;
    return _rangeTable[propertyId * 2 + 0];
}

PropertyStore::Value PropertyStore::value(uint32_t propertyId, size_t index) const
{
    if (!_rangeTable || propertyId >= _propertyCount) return {};
    const uint32_t count = _rangeTable[propertyId * 2 + 0];
    const uint32_t first = _rangeTable[propertyId * 2 + 1];
    if (index >= count) return {};
    const uint32_t slot = first + static_cast<uint32_t>(index);
    if (!_valueTable) return {};
    const uint32_t* entry = _valueTable + slot * 4;
    Value v;
    if (_strings && entry[0] <= _stringSize && entry[1] <= _stringSize - entry[0])
        v.key = std::string_view(_strings + entry[0], entry[1]);
    if (_strings && entry[2] <= _stringSize && entry[3] <= _stringSize - entry[2])
        v.value = std::string_view(_strings + entry[2], entry[3]);
    return v;
}

bool PropertyStore::find(uint32_t propertyId, std::string_view key, std::string_view* out) const
{
    const size_t count = valueCount(propertyId);
    for (size_t i = 0; i < count; ++i)
    {
        const Value v = value(propertyId, i);
        if (v.key == key)
        {
            if (out) *out = v.value;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Writer
// ---------------------------------------------------------------------------

bool writeModel(const std::string& path, const ModelBuild& build, std::string* error)
{
    // --- pack the string pool ------------------------------------------------
    std::vector<uint8_t> strings;
    std::vector<uint32_t> nameTable(build.properties.size() * 2, 0);
    std::vector<uint32_t> rangeTable(build.properties.size() * 2, 0);
    std::vector<uint32_t> valueTable;

    auto packString = [&](const std::string& s) -> uint32_t {
        const uint32_t offset = static_cast<uint32_t>(strings.size());
        appendBytes(&strings, s.data(), s.size());
        return offset;
    };

    for (size_t i = 0; i < build.properties.size(); ++i)
    {
        const PropertyBuild& prop = build.properties[i];
        nameTable[i * 2 + 0] = packString(prop.name);
        nameTable[i * 2 + 1] = static_cast<uint32_t>(prop.name.size());
        rangeTable[i * 2 + 0] = static_cast<uint32_t>(prop.values.size());
        rangeTable[i * 2 + 1] = static_cast<uint32_t>(valueTable.size() / 4);
        for (const auto& [key, val] : prop.values)
        {
            const uint32_t keyOffset = packString(key);
            const uint32_t keyLength = static_cast<uint32_t>(key.size());
            const uint32_t valOffset = packString(val);
            const uint32_t valLength = static_cast<uint32_t>(val.size());
            valueTable.push_back(keyOffset);
            valueTable.push_back(keyLength);
            valueTable.push_back(valOffset);
            valueTable.push_back(valLength);
        }
    }

    // --- geometry table ------------------------------------------------------
    std::vector<GeometryEntry> geometryTable(build.geometries.size());
    uint32_t runningVertices = 0;
    uint32_t runningIndices = 0;
    for (size_t i = 0; i < build.geometries.size(); ++i)
    {
        const GeometryBuild& geom = build.geometries[i];
        GeometryEntry& entry = geometryTable[i];
        // Geometry names share the property string pool; the entry offsets are
        // relative to the same section, so Model::geometry() can expose the
        // source mesh name without another section. Older files keep 0/0 and
        // read back as an empty view.
        entry.nameOffset = packString(geom.name);
        entry.nameLength = static_cast<uint32_t>(geom.name.size());
        entry.vertexOffset = runningVertices;
        entry.vertexCount = static_cast<uint32_t>(geom.positions.size() / 3);
        entry.indexOffset = runningIndices;
        entry.indexCount = static_cast<uint32_t>(geom.indices.size());
        // pad0 carries the material id (0 = default material); pad1 reserved.
        entry.pad0 = geom.materialId;
        for (int c = 0; c < 3; ++c)
        {
            entry.min[c] = geom.min[c];
            entry.extent[c] = geom.extent[c];
        }
        runningVertices += entry.vertexCount;
        runningIndices += entry.indexCount;
    }

    // --- concatenated pools --------------------------------------------------
    std::vector<int16_t> positions;
    std::vector<int8_t> normals;
    std::vector<uint32_t> indices;
    positions.reserve(runningVertices * 3);
    normals.reserve(runningVertices * 2);
    indices.reserve(runningIndices);
    for (const GeometryBuild& geom : build.geometries)
    {
        positions.insert(positions.end(), geom.positions.begin(), geom.positions.end());
        normals.insert(normals.end(), geom.normals.begin(), geom.normals.end());
        indices.insert(indices.end(), geom.indices.begin(), geom.indices.end());
    }

    // --- optional UV pool ----------------------------------------------------
    // Ranges parallel the geometry table and count floats (2 per vertex), the
    // same {first,count} pattern as edges. Empty geometries get count 0.
    std::vector<EdgeRange> uvRanges;
    std::vector<float> uvPool;
    bool hasUvs = false;
    for (const GeometryBuild& geom : build.geometries)
        if (!geom.uvs.empty()) { hasUvs = true; break; }
    if (hasUvs)
    {
        uvRanges.resize(build.geometries.size());
        uint32_t runningUvs = 0;
        for (size_t i = 0; i < build.geometries.size(); ++i)
        {
            const GeometryBuild& geom = build.geometries[i];
            uvRanges[i].first = runningUvs;
            uvRanges[i].count = static_cast<uint32_t>(geom.uvs.size());
            runningUvs += uvRanges[i].count;
            uvPool.insert(uvPool.end(), geom.uvs.begin(), geom.uvs.end());
        }
    }

    // --- section directory ---------------------------------------------------
    struct SectionPlan
    {
        uint32_t kind;
        uint32_t stride;
        uint64_t count;
        uint64_t bytes;
    };

    // The color section is optional: absent when the converter produced no
    // per-instance colors, so legacy builders keep writing byte-identical
    // files. The plan vector replaces the former fixed array for that reason.
    std::vector<SectionPlan> plans;
    plans.reserve(11);
    plans.push_back({kSectionGeometryTable, sizeof(GeometryEntry), geometryTable.size(), geometryTable.size() * sizeof(GeometryEntry)});
    plans.push_back({kSectionPositions, sizeof(int16_t), positions.size(), positions.size() * sizeof(int16_t)});
    plans.push_back({kSectionNormals, sizeof(int8_t), normals.size(), normals.size() * sizeof(int8_t)});
    plans.push_back({kSectionIndices, sizeof(uint32_t), indices.size(), indices.size() * sizeof(uint32_t)});
    plans.push_back({kSectionInstances, sizeof(Instance), build.instances.size(), build.instances.size() * sizeof(Instance)});
    if (!build.colors.empty())
    {
        plans.push_back({kSectionInstanceColor, sizeof(uint32_t), build.colors.size(), build.colors.size() * sizeof(uint32_t)});
    }
    plans.push_back({kSectionPropertyNames, sizeof(uint32_t) * 2, nameTable.size() / 2, nameTable.size() * sizeof(uint32_t)});
    plans.push_back({kSectionPropertyRanges, sizeof(uint32_t) * 2, rangeTable.size() / 2, rangeTable.size() * sizeof(uint32_t)});
    plans.push_back({kSectionPropertyValues, sizeof(uint32_t) * 4, valueTable.size() / 4, valueTable.size() * sizeof(uint32_t)});
    plans.push_back({kSectionStrings, 1, strings.size(), strings.size()});
    plans.push_back({kSectionTileTable, sizeof(TileRecord), build.tiles.size(), build.tiles.size() * sizeof(TileRecord)});
    if (!build.proxies.empty())
        plans.push_back({kSectionOcclusionProxy, sizeof(ProxyBox), build.proxies.size(),
                         build.proxies.size() * sizeof(ProxyBox)});
    const bool hasEdges = !build.edgeRanges.empty() && build.edgeRanges.size() == build.geometries.size();
    if (hasEdges)
    {
        plans.push_back({kSectionEdgeRanges, sizeof(EdgeRange), build.edgeRanges.size(),
                         build.edgeRanges.size() * sizeof(EdgeRange)});
        plans.push_back({kSectionEdgeIndices, sizeof(uint32_t), build.edgeIndices.size(),
                         build.edgeIndices.size() * sizeof(uint32_t)});
    }

    const bool hasTriColors = !build.triColorRanges.empty() && build.triColorRanges.size() == build.geometries.size();
    if (hasTriColors)
    {
        plans.push_back({kSectionTriColorRanges, sizeof(EdgeRange), build.triColorRanges.size(),
                         build.triColorRanges.size() * sizeof(EdgeRange)});
        plans.push_back({kSectionTriColors, sizeof(uint32_t), build.triColors.size(),
                         build.triColors.size() * sizeof(uint32_t)});
    }

    std::vector<uint8_t> sceneNodeBlob;
    if (!build.sceneNodes.empty() && build.instanceNodeIds.size() == build.instances.size()) {
        SceneNodeSectionHeader sh{};
        sh.nodeCount = static_cast<uint32_t>(build.sceneNodes.size());
        sh.namesBytes = static_cast<uint32_t>(build.sceneNodeNames.size());
        sh.instanceCount = static_cast<uint32_t>(build.instanceNodeIds.size());
        const size_t bytes = sizeof(SceneNodeSectionHeader)
            + (size_t)sh.nodeCount * sizeof(SceneNodeRecord)
            + sh.namesBytes
            + (size_t)sh.instanceCount * sizeof(int32_t);
        sceneNodeBlob.resize(bytes);
        uint8_t* p = sceneNodeBlob.data();
        std::memcpy(p, &sh, sizeof(sh)); p += sizeof(sh);
        std::memcpy(p, build.sceneNodes.data(), (size_t)sh.nodeCount * sizeof(SceneNodeRecord)); p += (size_t)sh.nodeCount * sizeof(SceneNodeRecord);
        if (sh.namesBytes) { std::memcpy(p, build.sceneNodeNames.data(), sh.namesBytes); p += sh.namesBytes; }
        std::memcpy(p, build.instanceNodeIds.data(), (size_t)sh.instanceCount * sizeof(int32_t));
        plans.push_back({kSectionSceneNodes, 1, sceneNodeBlob.size(), sceneNodeBlob.size()});
    }
    // Optional UV / material sections (texture pipeline, first step). Absent
    // for every existing asset, so old files stay byte-identical.
    if (hasUvs)
    {
        plans.push_back({kSectionUvRanges, sizeof(EdgeRange), uvRanges.size(),
                         uvRanges.size() * sizeof(EdgeRange)});
        plans.push_back({kSectionUvs, sizeof(float), uvPool.size(),
                         uvPool.size() * sizeof(float)});
    }
    if (!build.materials.empty())
        plans.push_back({kSectionMaterialTable, sizeof(MaterialRecord),
                         build.materials.size(),
                         build.materials.size() * sizeof(MaterialRecord)});
    if (!build.textures.empty())
    {
        plans.push_back({kSectionTextureTable, sizeof(TextureRecord),
                         build.textures.size(),
                         build.textures.size() * sizeof(TextureRecord)});
        plans.push_back({kSectionTextureData, 1, build.textureData.size(),
                         build.textureData.size()});
    }
    const size_t kSectionCount = plans.size();

    Header header;
    header.flags = build.header.flags;
    header.sectionCount = static_cast<uint32_t>(kSectionCount);
    header.geometryCount = static_cast<uint32_t>(build.geometries.size());
    header.instanceCount = static_cast<uint32_t>(build.instances.size());
    header.propertyCount = static_cast<uint32_t>(build.properties.size());
    for (int c = 0; c < 3; ++c)
    {
        header.min[c] = build.header.min[c];
        header.max[c] = build.header.max[c];
    }

    const uint64_t dirOffset = kHeaderBytes;
    header.sectionDirOffset = dirOffset;

    // Compute the payload offsets (sections are laid out in plan order).
    std::vector<SectionEntry> directory(kSectionCount);
    uint64_t cursor = dirOffset + kSectionCount * kSectionEntryBytes;
    for (size_t i = 0; i < kSectionCount; ++i)
    {
        directory[i].kind = plans[i].kind;
        directory[i].stride = plans[i].stride;
        directory[i].count = plans[i].count;
        directory[i].size = plans[i].bytes;
        directory[i].offset = cursor;
        cursor += plans[i].bytes;
    }

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file)
    {
        if (error) *error = "cannot open output file: " + path;
        return false;
    }

    // --- header + directory --------------------------------------------------
    std::vector<uint8_t> prologue;
    prologue.reserve(kHeaderBytes + directory.size() * kSectionEntryBytes);
    encodeHeader(&prologue, header);
    for (const SectionEntry& entry : directory) encodeSectionEntry(&prologue, entry);
    file.write(reinterpret_cast<const char*>(prologue.data()),
               static_cast<std::streamsize>(prologue.size()));

    // --- sections ------------------------------------------------------------
    auto writeBlob = [&](const void* data, size_t bytes) {
        if (bytes == 0) return;
        file.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(bytes));
    };

    writeBlob(geometryTable.data(), geometryTable.size() * sizeof(GeometryEntry));
    writeBlob(positions.data(), positions.size() * sizeof(int16_t));
    writeBlob(normals.data(), normals.size() * sizeof(int8_t));
    writeBlob(indices.data(), indices.size() * sizeof(uint32_t));
    writeBlob(build.instances.data(), build.instances.size() * sizeof(Instance));
    // Plan order places the optional color section right after the instances.
    if (!build.colors.empty())
    {
        writeBlob(build.colors.data(), build.colors.size() * sizeof(uint32_t));
    }
    writeBlob(nameTable.data(), nameTable.size() * sizeof(uint32_t));
    writeBlob(rangeTable.data(), rangeTable.size() * sizeof(uint32_t));
    writeBlob(valueTable.data(), valueTable.size() * sizeof(uint32_t));
    writeBlob(strings.data(), strings.size());
    writeBlob(build.tiles.data(), build.tiles.size() * sizeof(TileRecord));
    if (!build.proxies.empty())
        writeBlob(build.proxies.data(), build.proxies.size() * sizeof(ProxyBox));
    if (hasEdges)
    {
        writeBlob(build.edgeRanges.data(), build.edgeRanges.size() * sizeof(EdgeRange));
        writeBlob(build.edgeIndices.data(), build.edgeIndices.size() * sizeof(uint32_t));
    }
    if (hasTriColors)
    {
        writeBlob(build.triColorRanges.data(), build.triColorRanges.size() * sizeof(EdgeRange));
        writeBlob(build.triColors.data(), build.triColors.size() * sizeof(uint32_t));
    }
    if (!sceneNodeBlob.empty())
        writeBlob(sceneNodeBlob.data(), sceneNodeBlob.size());
    if (hasUvs)
    {
        writeBlob(uvRanges.data(), uvRanges.size() * sizeof(EdgeRange));
        writeBlob(uvPool.data(), uvPool.size() * sizeof(float));
    }
    if (!build.materials.empty())
        writeBlob(build.materials.data(), build.materials.size() * sizeof(MaterialRecord));
    if (!build.textures.empty())
    {
        writeBlob(build.textures.data(), build.textures.size() * sizeof(TextureRecord));
        writeBlob(build.textureData.data(), build.textureData.size());
    }

    file.flush();
    if (!file)
    {
        if (error) *error = "write failed: " + path;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// Reader (memory mapped)
// ---------------------------------------------------------------------------

bool Model::open(const std::string& path, std::string* error)
{
    close();

    if (!_file.open(path, error)) return false;
    const uint8_t* base = _file.data();
    const size_t size = _file.size();
    if (size < kHeaderBytes)
    {
        if (error) *error = "file too small for an FVM header";
        close();
        return false;
    }

    decodeHeader(base, &_header);
    if (_header.magic != kMagic)
    {
        if (error) *error = "invalid FVM magic";
        close();
        return false;
    }
    if (_header.version != kVersion)
    {
        if (error) *error = "unsupported FVM version";
        close();
        return false;
    }

    const uint64_t dirOffset = _header.sectionDirOffset;
    // Subtraction form: `dirOffset + count*bytes` can wrap in uint64 and
    // masquerade as in-bounds. Check the lower bound first, then compare the
    // remaining bytes against the directory size.
    const uint64_t dirBytes = static_cast<uint64_t>(_header.sectionCount) * kSectionEntryBytes;
    if (dirOffset < kHeaderBytes || dirOffset > size || dirBytes > size - dirOffset)
    {
        if (error) *error = "section directory out of bounds";
        close();
        return false;
    }

    std::vector<SectionEntry> directory(_header.sectionCount);
    for (uint32_t i = 0; i < _header.sectionCount; ++i)
        decodeSectionEntry(base + dirOffset + static_cast<uint64_t>(i) * kSectionEntryBytes, &directory[i]);

    const SectionEntry* positions = nullptr;
    const SectionEntry* normals = nullptr;
    const SectionEntry* indices = nullptr;
    const SectionEntry* geometryTable = nullptr;
    const SectionEntry* instances = nullptr;
    const SectionEntry* propertyNames = nullptr;
    const SectionEntry* propertyRanges = nullptr;
    const SectionEntry* propertyValues = nullptr;
    const SectionEntry* strings = nullptr;
    const SectionEntry* tileTable = nullptr;
    const SectionEntry* instanceColors = nullptr;
    const SectionEntry* occlusionProxy = nullptr;
    const SectionEntry* edgeRangesSec = nullptr;
    const SectionEntry* edgeIndicesSec = nullptr;
    const SectionEntry* triColorRangesSec = nullptr;
    const SectionEntry* triColorsSec = nullptr;
    const SectionEntry* sceneNodesSec = nullptr;
    const SectionEntry* uvRangesSec = nullptr;
    const SectionEntry* uvsSec = nullptr;
    const SectionEntry* materialsSec = nullptr;
    const SectionEntry* textureTableSec = nullptr;
    const SectionEntry* textureDataSec = nullptr;

    for (uint32_t i = 0; i < _header.sectionCount; ++i)
    {
        const SectionEntry& entry = directory[i];
        // Subtraction form: `offset + size` wraps in uint64 for a crafted
        // near-UINT64_MAX offset, letting a section map outside the file.
        if (entry.offset > size || entry.size > size - entry.offset)
        {
            if (error) *error = "section out of bounds";
            close();
            return false;
        }
        switch (entry.kind)
        {
        case kSectionGeometryTable: geometryTable = &entry; break;
        case kSectionPositions: positions = &entry; break;
        case kSectionNormals: normals = &entry; break;
        case kSectionIndices: indices = &entry; break;
        case kSectionInstances: instances = &entry; break;
        case kSectionPropertyNames: propertyNames = &entry; break;
        case kSectionPropertyRanges: propertyRanges = &entry; break;
        case kSectionPropertyValues: propertyValues = &entry; break;
        case kSectionStrings: strings = &entry; break;
        case kSectionTileTable: tileTable = &entry; break;
        case kSectionInstanceColor: instanceColors = &entry; break;
        case kSectionOcclusionProxy: occlusionProxy = &entry; break;
        case kSectionEdgeRanges: edgeRangesSec = &entry; break;
        case kSectionEdgeIndices: edgeIndicesSec = &entry; break;
        case kSectionTriColorRanges: triColorRangesSec = &entry; break;
        case kSectionTriColors: triColorsSec = &entry; break;
        case kSectionSceneNodes: sceneNodesSec = &entry; break;
        case kSectionUvRanges: uvRangesSec = &entry; break;
        case kSectionUvs: uvsSec = &entry; break;
        case kSectionMaterialTable: materialsSec = &entry; break;
        case kSectionTextureTable: textureTableSec = &entry; break;
        case kSectionTextureData: textureDataSec = &entry; break;
        default: break;
        }
    }

    if (!instances || !geometryTable || !positions || !normals || !indices)
    {
        if (error) *error = "FVM file is missing mandatory sections";
        close();
        return false;
    }

    _instances = reinterpret_cast<const Instance*>(base + instances->offset);
    _instanceBytes = instances->size;
    _positionBytes = positions->size;
    _normalBytes = normals->size;
    _indexBytes = indices->size;

    if (tileTable)
    {
        // The tile table is optional (older v3 files have none) but must be a
        // whole number of 48-byte records.
        if (tileTable->size % sizeof(TileRecord) != 0)
        {
            if (error) *error = "tile table size is not a multiple of the tile record";
            close();
            return false;
        }
        _tiles = reinterpret_cast<const TileRecord*>(base + tileTable->offset);
        _tileCount = tileTable->size / sizeof(TileRecord);
    }

    if (occlusionProxy)
    {
        // Optional section: kProxiesPerTile boxes per tile, in tile order.
        // A size mismatch (or a file without a tile table) is treated as
        // absent rather than failing the load.
        const size_t expected = _tileCount * kProxiesPerTile * sizeof(ProxyBox);
        if (_tileCount > 0 && occlusionProxy->size == expected)
        {
            _proxies = reinterpret_cast<const ProxyBox*>(base + occlusionProxy->offset);
            _proxyCount = _tileCount * kProxiesPerTile;
        }
    }



    if (instanceColors)
    {
        // Optional section: 4 bytes (RGBA8 packed in a uint32) per instance.
        // A size mismatch is tolerated as absent - the viewer renders with
        // its default base color instead of failing the whole load.
        if (instanceColors->size == _header.instanceCount * sizeof(uint32_t))
        {
            _colors = reinterpret_cast<const uint32_t*>(base + instanceColors->offset);
            _colorCount = instanceColors->size / sizeof(uint32_t);
        }
    }

    // Optional edge overlay: both sections must be present and consistent.
    if (edgeRangesSec && edgeIndicesSec)
    {
        const bool rangesOk = edgeRangesSec->size == _header.geometryCount * sizeof(EdgeRange);
        const bool indicesOk = (edgeIndicesSec->size % sizeof(uint32_t)) == 0;
        if (rangesOk && indicesOk)
        {
            _edgeRanges = reinterpret_cast<const EdgeRange*>(base + edgeRangesSec->offset);
            _edgeRangeCount = _header.geometryCount;
            _edgeIndices = reinterpret_cast<const uint32_t*>(base + edgeIndicesSec->offset);
            _edgeIndexCount = edgeIndicesSec->size / sizeof(uint32_t);
        }
    }

    // Optional per-face material colors (one RGBA8 per triangle).
    if (triColorRangesSec && triColorsSec)
    {
        const bool rangesOk = triColorRangesSec->size == _header.geometryCount * sizeof(EdgeRange);
        const bool colorsOk = (triColorsSec->size % sizeof(uint32_t)) == 0;
        if (rangesOk && colorsOk)
        {
            _triColorRanges = reinterpret_cast<const EdgeRange*>(base + triColorRangesSec->offset);
            _triColorRangeCount = _header.geometryCount;
            _triColors = reinterpret_cast<const uint32_t*>(base + triColorsSec->offset);
            _triColorCount = triColorsSec->size / sizeof(uint32_t);
        }
    }

    // Optional UV pool: ranges parallel the geometry table, counted in floats.
    if (uvRangesSec && uvsSec)
    {
        const bool rangesOk = uvRangesSec->size == _header.geometryCount * sizeof(EdgeRange);
        const bool uvsOk = (uvsSec->size % (2 * sizeof(float))) == 0;
        if (rangesOk && uvsOk)
        {
            _uvRanges = reinterpret_cast<const EdgeRange*>(base + uvRangesSec->offset);
            _uvRangeCount = _header.geometryCount;
            _uvs = reinterpret_cast<const float*>(base + uvsSec->offset);
            _uvCount = uvsSec->size / sizeof(float);
        }
    }
    if (materialsSec && (materialsSec->size % sizeof(MaterialRecord)) == 0)
    {
        _materials = reinterpret_cast<const MaterialRecord*>(base + materialsSec->offset);
        _materialCount = materialsSec->size / sizeof(MaterialRecord);
    }
    // Optional texture table + embedded pixels. Both sections must agree.
    if (textureTableSec && textureDataSec &&
        (textureTableSec->size % sizeof(TextureRecord)) == 0)
    {
        _textures = reinterpret_cast<const TextureRecord*>(base + textureTableSec->offset);
        _textureCount = textureTableSec->size / sizeof(TextureRecord);
        _texturePixels = base + textureDataSec->offset;
        _texturePixelBytes = textureDataSec->size;
    }

    _properties._strings = strings ? reinterpret_cast<const char*>(base + strings->offset) : nullptr;
    _properties._stringSize = strings ? strings->size : 0;
    _properties._nameTable = propertyNames
        ? reinterpret_cast<const uint32_t*>(base + propertyNames->offset) : nullptr;
    _properties._rangeTable = propertyRanges
        ? reinterpret_cast<const uint32_t*>(base + propertyRanges->offset) : nullptr;
    _properties._valueTable = propertyValues
        ? reinterpret_cast<const uint32_t*>(base + propertyValues->offset) : nullptr;
    _properties._propertyCount = _header.propertyCount;

    _geometryTable = base + geometryTable->offset;
    _positions = reinterpret_cast<const int16_t*>(base + positions->offset);
    _normals = reinterpret_cast<const int8_t*>(base + normals->offset);
    _indices = reinterpret_cast<const uint32_t*>(base + indices->offset);

    if (sceneNodesSec && sceneNodesSec->size >= sizeof(SceneNodeSectionHeader)) {
        const auto* sh = reinterpret_cast<const SceneNodeSectionHeader*>(base + sceneNodesSec->offset);
        const size_t need = sizeof(SceneNodeSectionHeader)
            + (size_t)sh->nodeCount * sizeof(SceneNodeRecord)
            + (size_t)sh->namesBytes
            + (size_t)sh->instanceCount * sizeof(int32_t);
        if (sh->nodeCount > 0 && sceneNodesSec->size >= need) {
            const uint8_t* p = base + sceneNodesSec->offset + sizeof(SceneNodeSectionHeader);
            _sceneNodes = reinterpret_cast<const SceneNodeRecord*>(p);
            _sceneNodeCount = sh->nodeCount;
            p += (size_t)sh->nodeCount * sizeof(SceneNodeRecord);
            _sceneNodeNames = reinterpret_cast<const char*>(p);
            _sceneNodeNamesBytes = sh->namesBytes;
            p += sh->namesBytes;
            _instanceNodeIds = reinterpret_cast<const int32_t*>(p);
            if (sh->instanceCount != _header.instanceCount) {
                _sceneNodes = nullptr; _sceneNodeCount = 0; _sceneNodeNames = nullptr; _sceneNodeNamesBytes = 0; _instanceNodeIds = nullptr;
            }
        }
    }

    return true;
}

void Model::close()
{
    _instances = nullptr;
    _tiles = nullptr;
    _tileCount = 0;
    _proxies = nullptr;
    _proxyCount = 0;
    _colors = nullptr;
    _colorCount = 0;
    _geometryTable = nullptr;
    _positions = nullptr;
    _normals = nullptr;
    _indices = nullptr;
    _properties = PropertyStore();
    _positionBytes = _normalBytes = _indexBytes = _instanceBytes = 0;
    _edgeRanges = nullptr;
    _edgeRangeCount = 0;
    _edgeIndices = nullptr;
    _edgeIndexCount = 0;
    _triColorRanges = nullptr;
    _triColorRangeCount = 0;
    _triColors = nullptr;
    _triColorCount = 0;
    _uvRanges = nullptr;
    _uvRangeCount = 0;
    _uvs = nullptr;
    _uvCount = 0;
    _materials = nullptr;
    _materialCount = 0;
    _textures = nullptr;
    _textureCount = 0;
    _texturePixels = nullptr;
    _texturePixelBytes = 0;
    _sceneNodes = nullptr;
    _sceneNodeCount = 0;
    _sceneNodeNames = nullptr;
    _sceneNodeNamesBytes = 0;
    _instanceNodeIds = nullptr;
    _header = Header();
    _file.close();
}

GeometryView Model::geometry(size_t index) const
{
    GeometryView view;
    if (!_geometryTable || index >= _header.geometryCount) return view;

    const GeometryEntry& entry = *reinterpret_cast<const GeometryEntry*>(
        _geometryTable + index * sizeof(GeometryEntry));
    view.name = (_properties._strings && entry.nameOffset <= _properties._stringSize &&
                 entry.nameLength <= _properties._stringSize - entry.nameOffset)
                    ? std::string_view(_properties._strings + entry.nameOffset, entry.nameLength)
                    : std::string_view();
    view.positions = _positions + static_cast<size_t>(entry.vertexOffset) * 3;
    view.positionCount = static_cast<size_t>(entry.vertexCount) * 3;
    view.normals = _normals + static_cast<size_t>(entry.vertexOffset) * 2;
    view.normalCount = static_cast<size_t>(entry.vertexCount) * 2;
    view.indices = _indices + entry.indexOffset;
    view.indexCount = entry.indexCount;
    if (_edgeRanges && index < _edgeRangeCount && _edgeIndices)
    {
        const EdgeRange& er = _edgeRanges[index];
        view.edges = _edgeIndices + er.first;
        // EdgeRange::count counts uint32 indices (2 per edge); consumers use
        // GeometryView::edgeCount as an edge count and multiply by two.
        view.edgeCount = er.count / 2;
    }
    if (_uvRanges && index < _uvRangeCount && _uvs)
    {
        const EdgeRange& ur = _uvRanges[index];
        view.uvs = _uvs + ur.first;
        view.uvCount = ur.count; // floats (2 per vertex)
    }
    view.materialId = entry.pad0;
    for (int c = 0; c < 3; ++c)
    {
        view.min[c] = entry.min[c];
        view.extent[c] = entry.extent[c];
    }
    return view;
}

} // namespace fvm
