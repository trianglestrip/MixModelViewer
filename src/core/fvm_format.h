// FVM v2 - compact mesh format for GPU-driven rendering.
// Separates unique geometry from instances so that 310k instances stay cheap.
#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace fvm {

constexpr uint32_t kMagic = 0x324D5646; // 'FVM2'
constexpr uint16_t kVersion = 2;

struct Header
{
    uint32_t magic = kMagic;
    uint16_t version = kVersion;
    uint16_t reserved = 0;
    uint32_t geometryCount = 0;
    uint32_t instanceCount = 0;
    uint32_t propertyCount = 0;
    float min[3] = {0, 0, 0};
    float max[3] = {0, 0, 0};
};

struct Geometry
{
    std::string name;
    // Quantized positions: 3 * int16 per vertex.
    std::vector<int16_t> positions;
    // Oct-encoded normals: 2 * int8 per vertex.
    std::vector<int8_t> normals;
    std::vector<uint32_t> indices;
    // Dequantization params: min + extent per axis.
    float min[3] = {0, 0, 0};
    float extent[3] = {1, 1, 1};
};

// Matches gpu::InstanceRecord (std430, 64 bytes).
struct Instance
{
    float q[4] = {0, 0, 0, 1};
    float t[3] = {0, 0, 0};
    float scale = 1.0f;
    uint32_t geometryId = 0;
    uint32_t visible = 1;
    uint32_t propertyId = 0;
    uint32_t tileId = 0;
};

struct PropertyRecord
{
    std::string name;
    std::unordered_map<std::string, std::string> values;
};

struct Model
{
    Header header;
    std::vector<Geometry> geometries;
    std::vector<Instance> instances;
    std::vector<PropertyRecord> properties;
};

bool writeModel(const std::string& path, const Model& model, std::string* error = nullptr);
bool readModel(const std::string& path, Model* model, std::string* error = nullptr);

} // namespace fvm
