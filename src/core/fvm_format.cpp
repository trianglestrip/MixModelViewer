// FVM v2 binary serialization.
#include "fvm_format.h"

#include <cstring>
#include <fstream>

namespace fvm {
namespace {

template <typename T>
void append(std::vector<uint8_t>* out, const T& value)
{
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&value);
    out->insert(out->end(), p, p + sizeof(T));
}

template <typename T>
void appendArray(std::vector<uint8_t>* out, const std::vector<T>& values)
{
    if (values.empty()) return;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(values.data());
    out->insert(out->end(), p, p + values.size() * sizeof(T));
}

template <typename T>
bool consume(const std::vector<uint8_t>& data, size_t* offset, T* value)
{
    if (*offset > data.size() || data.size() - *offset < sizeof(T)) return false;
    std::memcpy(value, data.data() + *offset, sizeof(T));
    *offset += sizeof(T);
    return true;
}

template <typename T>
bool consumeArray(const std::vector<uint8_t>& data, size_t* offset, size_t count, std::vector<T>* out)
{
    const size_t bytes = count * sizeof(T);
    if (*offset > data.size() || data.size() - *offset < bytes) return false;
    out->resize(count);
    if (count)
    {
        std::memcpy(out->data(), data.data() + *offset, bytes);
        *offset += bytes;
    }
    return true;
}

bool consumeString(const std::vector<uint8_t>& data, size_t* offset, std::string* value)
{
    uint32_t size = 0;
    if (!consume(data, offset, &size)) return false;
    if (*offset > data.size() || data.size() - *offset < size) return false;
    value->assign(reinterpret_cast<const char*>(data.data() + *offset), size);
    *offset += size;
    return true;
}

void appendString(std::vector<uint8_t>* out, const std::string& value)
{
    append(out, static_cast<uint32_t>(value.size()));
    out->insert(out->end(), value.begin(), value.end());
}

} // namespace

bool writeModel(const std::string& path, const Model& model, std::string* error)
{
    std::vector<uint8_t> blob;
    blob.reserve(1 << 20);
    append(&blob, model.header);

    for (const Geometry& geom : model.geometries)
    {
        appendString(&blob, geom.name);
        const uint32_t vertexCount = static_cast<uint32_t>(geom.positions.size() / 3);
        append(&blob, vertexCount);
        append(&blob, static_cast<uint32_t>(geom.indices.size()));
        for (int c = 0; c < 3; ++c) append(&blob, geom.min[c]);
        for (int c = 0; c < 3; ++c) append(&blob, geom.extent[c]);
        appendArray(&blob, geom.positions);
        appendArray(&blob, geom.normals);
        appendArray(&blob, geom.indices);
    }

    appendArray(&blob, model.instances);

    for (const PropertyRecord& prop : model.properties)
    {
        appendString(&blob, prop.name);
        append(&blob, static_cast<uint32_t>(prop.values.size()));
        for (const auto& [key, value] : prop.values)
        {
            appendString(&blob, key);
            appendString(&blob, value);
        }
    }

    std::ofstream file(path, std::ios::binary);
    if (!file)
    {
        if (error) *error = "cannot open output file: " + path;
        return false;
    }
    file.write(reinterpret_cast<const char*>(blob.data()), static_cast<std::streamsize>(blob.size()));
    return true;
}

bool readModel(const std::string& path, Model* model, std::string* error)
{
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file)
    {
        if (error) *error = "cannot open input file: " + path;
        return false;
    }
    const std::streamsize size = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> blob(static_cast<size_t>(size));
    file.read(reinterpret_cast<char*>(blob.data()), size);

    size_t offset = 0;
    if (!consume(blob, &offset, &model->header) || model->header.magic != kMagic)
    {
        if (error) *error = "invalid FVM2 magic";
        return false;
    }
    if (model->header.version != kVersion)
    {
        if (error) *error = "unsupported FVM version";
        return false;
    }

    model->geometries.resize(model->header.geometryCount);
    for (Geometry& geom : model->geometries)
    {
        uint32_t vertexCount = 0;
        uint32_t indexCount = 0;
        if (!consumeString(blob, &offset, &geom.name)) return false;
        if (!consume(blob, &offset, &vertexCount)) return false;
        if (!consume(blob, &offset, &indexCount)) return false;
        for (int c = 0; c < 3; ++c) if (!consume(blob, &offset, &geom.min[c])) return false;
        for (int c = 0; c < 3; ++c) if (!consume(blob, &offset, &geom.extent[c])) return false;
        if (!consumeArray(blob, &offset, static_cast<size_t>(vertexCount) * 3, &geom.positions)) return false;
        if (!consumeArray(blob, &offset, static_cast<size_t>(vertexCount) * 2, &geom.normals)) return false;
        if (!consumeArray(blob, &offset, indexCount, &geom.indices)) return false;
    }

    if (!consumeArray(blob, &offset, model->header.instanceCount, &model->instances)) return false;

    model->properties.resize(model->header.propertyCount);
    for (PropertyRecord& prop : model->properties)
    {
        uint32_t valueCount = 0;
        if (!consumeString(blob, &offset, &prop.name)) return false;
        if (!consume(blob, &offset, &valueCount)) return false;
        for (uint32_t i = 0; i < valueCount; ++i)
        {
            std::string key, value;
            if (!consumeString(blob, &offset, &key)) return false;
            if (!consumeString(blob, &offset, &value)) return false;
            prop.values.emplace(std::move(key), std::move(value));
        }
    }
    return true;
}

} // namespace fvm
