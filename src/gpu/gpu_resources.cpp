#include "gpu_resources.h"

#include <algorithm>
#include <cstring>

namespace gpu {

void UploadedBuffers::destroy(osg::GLExtensions* g)
{
    if (vao) g->glDeleteVertexArrays(1, &vao);
    const unsigned int buffers[] = {vbo, ebo, instanceSsbo, compactSsbo,
                                    countSsbo, commandSsbo, geometrySsbo, geomOffsetSsbo};
    for (unsigned int b : buffers)
    {
        if (b) g->glDeleteBuffers(1, &b);
    }
    vao = vbo = ebo = instanceSsbo = compactSsbo = 0;
    countSsbo = commandSsbo = geometrySsbo = geomOffsetSsbo = 0;
    initialCommands.clear();
}

namespace {

unsigned int makeBuffer(osg::GLExtensions* g, GLenum target,
                        size_t bytes, const void* data, GLenum usage)
{
    unsigned int id = 0;
    g->glGenBuffers(1, &id);
    g->glBindBuffer(target, id);
    g->glBufferData(target, static_cast<GLsizeiptr>(bytes), data, usage);
    g->glBindBuffer(target, 0);
    return id;
}

} // namespace

bool upload(osg::GLExtensions* g, const fvm::Model& model,
            UploadedBuffers* out, std::string* error)
{
    out->geometryCount = model.geometries.size();
    out->instanceCount = model.instances.size();

    size_t totalVertices = 0;
    size_t totalIndices = 0;
    for (const fvm::Geometry& geom : model.geometries)
    {
        totalVertices += geom.positions.size() / 3;
        totalIndices += geom.indices.size();
    }

    std::vector<float> vertices;
    vertices.reserve(totalVertices * 6);
    std::vector<uint32_t> indices;
    indices.reserve(totalIndices);
    std::vector<GeometryRecord> geomRecords;
    geomRecords.reserve(model.geometries.size());
    std::vector<uint32_t> geomOffsets(model.geometries.size(), 0);
    std::vector<DrawElementsIndirectCommand> commands;
    commands.reserve(model.geometries.size());

    uint32_t baseVertex = 0;
    uint32_t firstIndex = 0;
    for (const fvm::Geometry& geom : model.geometries)
    {
        const size_t vertexCount = geom.positions.size() / 3;
        for (size_t v = 0; v < vertexCount; ++v)
        {
            for (int c = 0; c < 3; ++c)
            {
                const float q = static_cast<float>(geom.positions[v * 3 + c]);
                vertices.push_back(geom.min[c] + (q + 16384.0f) / 32767.0f * geom.extent[c]);
            }
            float nx = static_cast<float>(geom.normals[v * 2 + 0]) / 127.0f;
            float ny = static_cast<float>(geom.normals[v * 2 + 1]) / 127.0f;
            float nz = 1.0f - std::fabs(nx) - std::fabs(ny);
            const float len = std::sqrt(nx * nx + ny * ny + nz * nz) + 1e-8f;
            vertices.push_back(nx / len);
            vertices.push_back(ny / len);
            vertices.push_back(nz / len);
        }
        for (uint32_t idx : geom.indices) indices.push_back(baseVertex + idx);

        GeometryRecord record{};
        record.firstIndex = firstIndex;
        record.count = static_cast<uint32_t>(geom.indices.size());
        record.baseVertex = 0; // indices already rebased
        for (int c = 0; c < 3; ++c)
        {
            record.min[c] = geom.min[c];
            record.extent[c] = geom.extent[c];
        }
        geomRecords.push_back(record);

        DrawElementsIndirectCommand cmd{};
        cmd.count = static_cast<uint32_t>(geom.indices.size());
        cmd.instanceCount = 0;
        cmd.firstIndex = firstIndex;
        cmd.baseVertex = 0;
        cmd.baseInstance = 0; // filled after geomOffsets are computed
        commands.push_back(cmd);

        baseVertex += static_cast<uint32_t>(vertexCount);
        firstIndex += static_cast<uint32_t>(geom.indices.size());
    }

    // Each instance belongs to exactly one geometry; the compact SSBO is N*4 bytes.
    std::vector<uint32_t> capacity(std::max<size_t>(1, geomRecords.size()), 0);
    for (const fvm::Instance& inst : model.instances)
    {
        if (inst.geometryId < capacity.size()) ++capacity[inst.geometryId];
    }
    uint32_t running = 0;
    for (size_t g = 0; g < geomRecords.size(); ++g)
    {
        geomOffsets[g] = running;
        commands[g].baseInstance = running;
        running += capacity[g];
    }
    out->initialCommands = commands;

    std::vector<InstanceRecord> instances;
    instances.reserve(model.instances.size());
    for (const fvm::Instance& src : model.instances)
    {
        InstanceRecord dst{};
        std::memcpy(dst.q, src.q, sizeof(dst.q));
        std::memcpy(dst.t, src.t, sizeof(dst.t));
        dst.scale = src.scale;
        dst.geometryId = src.geometryId;
        dst.visible = src.visible;
        dst.propertyId = src.propertyId;
        dst.tileId = src.tileId;
        instances.push_back(dst);
    }

    out->vbo = makeBuffer(g, GL_ARRAY_BUFFER, vertices.size() * sizeof(float),
                          vertices.empty() ? nullptr : vertices.data(), GL_STATIC_DRAW);
    out->ebo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(uint32_t),
                          indices.empty() ? nullptr : indices.data(), GL_STATIC_DRAW);

    // OpenGL 4.6 core profile requires a bound VAO for vertex attribute setup.
    g->glGenVertexArrays(1, &out->vao);
    g->glBindVertexArray(out->vao);
    g->glBindBuffer(GL_ARRAY_BUFFER, out->vbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void*>(0));
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void*>(12));
    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);

    out->instanceSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   instances.size() * sizeof(InstanceRecord),
                                   instances.empty() ? nullptr : instances.data(), GL_DYNAMIC_DRAW);
    out->compactSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                  static_cast<size_t>(running) * sizeof(uint32_t),
                                  nullptr, GL_DYNAMIC_DRAW);
    out->countSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                std::max<size_t>(1, geomRecords.size()) * sizeof(uint32_t),
                                nullptr, GL_DYNAMIC_DRAW);
    out->commandSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                  commands.size() * sizeof(DrawElementsIndirectCommand),
                                  commands.empty() ? nullptr : commands.data(), GL_DYNAMIC_DRAW);
    out->geometrySsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   geomRecords.size() * sizeof(GeometryRecord),
                                   geomRecords.empty() ? nullptr : geomRecords.data(), GL_STATIC_DRAW);
    out->geomOffsetSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     geomOffsets.size() * sizeof(uint32_t),
                                     geomOffsets.empty() ? nullptr : geomOffsets.data(), GL_STATIC_DRAW);

    if (error) error->clear();
    return true;
}

void clearCounts(osg::GLExtensions* g, const UploadedBuffers& buffers)
{
    if (buffers.geometryCount == 0) return;
    const size_t bytes = buffers.geometryCount * sizeof(uint32_t);
    std::vector<uint32_t> zeros(buffers.geometryCount, 0);

    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers.countSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                       static_cast<GLsizeiptr>(bytes), zeros.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, buffers.commandSsbo);
    g->glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0,
                       static_cast<GLsizeiptr>(buffers.initialCommands.size() *
                                               sizeof(DrawElementsIndirectCommand)),
                       buffers.initialCommands.data());
    g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
}

} // namespace gpu
