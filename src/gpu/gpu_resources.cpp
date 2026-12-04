#include "gpu_resources.h"

#include <algorithm>
#include <cstring>

namespace gpu {

void UploadedBuffers::destroy(osg::GLExtensions* g)
{
    if (vao) g->glDeleteVertexArrays(1, &vao);
    const unsigned int buffers[] = {positionVbo, normalVbo, ebo, instanceSsbo, compactSsbo,
                                    colorSsbo,
                                    pickCountSsbo, pickCommandSsbo,
                                    geometrySsbo, geomOffsetSsbo,
                                    tileSsbo, tileVisibleSsbo, tileActivationSsbo,
                                    proxySsbo, lodCountSsbo};
    for (unsigned int b : buffers)
    {
        if (b) g->glDeleteBuffers(1, &b);
    }
    for (unsigned int& b : countSsbo)
    {
        if (b) g->glDeleteBuffers(1, &b);
        b = 0;
    }
    for (unsigned int& b : commandSsbo)
    {
        if (b) g->glDeleteBuffers(1, &b);
        b = 0;
    }
    vao = positionVbo = normalVbo = ebo = instanceSsbo = compactSsbo = 0;
    colorSsbo = 0;
    hasColors = false;
    pickCountSsbo = pickCommandSsbo = geometrySsbo = geomOffsetSsbo = 0;
    tileSsbo = tileVisibleSsbo = tileActivationSsbo = proxySsbo = lodCountSsbo = 0;
    tileCount = 0;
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
    out->geometryCount = model.geometryCount();
    out->instanceCount = model.instanceCount();

    // The mapped model keeps every bulk array in the page cache. We build
    // only the small metadata (geometry records, offsets, commands) on the
    // heap; the vertex, index and instance data is uploaded by pointer.
    std::vector<GeometryRecord> geomRecords;
    geomRecords.reserve(model.geometryCount());
    std::vector<uint32_t> geomOffsets(model.geometryCount(), 0);
    std::vector<DrawElementsIndirectCommand> commands;
    commands.reserve(model.geometryCount());

    // Per-geometry instance capacity drives the compact buffer layout.
    std::vector<uint32_t> capacity(model.geometryCount(), 0);
    const fvm::Instance* instances = model.instanceData();
    if (instances)
    {
        for (size_t i = 0; i < model.instanceCount(); ++i)
        {
            const uint32_t gid = instances[i].geometryId;
            if (gid < capacity.size()) ++capacity[gid];
        }
    }
    out->geometryCapacity = capacity;

    uint32_t running = 0;
    for (size_t g = 0; g < model.geometryCount(); ++g)
    {
        const fvm::GeometryView geom = model.geometry(g);
        GeometryRecord record{};
        record.firstIndex = static_cast<uint32_t>(geom.indices - model.indicesBase());
        record.count = static_cast<uint32_t>(geom.indexCount);
        record.baseVertex = static_cast<uint32_t>(geom.positions - model.positionsBase()) / 3;
        for (int c = 0; c < 3; ++c)
        {
            record.min[c] = geom.min[c];
            record.extent[c] = geom.extent[c];
        }
        geomRecords.push_back(record);

        DrawElementsIndirectCommand cmd{};
        cmd.count = static_cast<uint32_t>(geom.indexCount);
        cmd.instanceCount = 0;
        cmd.firstIndex = record.firstIndex;
        cmd.baseVertex = record.baseVertex;
        // baseInstance carries the geometry id so the vertex shader can look
        // up the geometry record and the compact list offset without a
        // uniform change between the indirect draws.
        cmd.baseInstance = static_cast<uint32_t>(g);
        commands.push_back(cmd);

        geomOffsets[g] = running;
        running += capacity[g];
    }
    out->initialCommands = commands;

    out->positionVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                  model.positionBytes(), model.positionsBase(),
                                  GL_STATIC_DRAW);
    out->normalVbo = makeBuffer(g, GL_ARRAY_BUFFER,
                                 model.normalBytes(), model.normalsBase(),
                                 GL_STATIC_DRAW);
    out->ebo = makeBuffer(g, GL_ELEMENT_ARRAY_BUFFER,
                           model.indexBytes(), model.indicesBase(), GL_STATIC_DRAW);

    // OpenGL 4.6 core profile requires a bound VAO for vertex attribute setup.
    g->glGenVertexArrays(1, &out->vao);
    g->glBindVertexArray(out->vao);

    // Positions: 3 x int16, stride 6 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out->positionVbo);
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_SHORT, GL_FALSE, 6, reinterpret_cast<void*>(0));
    // Normals: 2 x int8 (oct encoded), stride 2 bytes.
    g->glBindBuffer(GL_ARRAY_BUFFER, out->normalVbo);
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 2, GL_BYTE, GL_FALSE, 2, reinterpret_cast<void*>(0));

    g->glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, out->ebo);
    g->glBindVertexArray(0);

    // The instance array has exactly the std430 layout of InstanceRecord, so
    // the mapped bytes go straight to the GPU with no conversion step.
    out->instanceSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   model.instanceBytes(), instances,
                                   GL_DYNAMIC_DRAW);
    out->compactSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                  static_cast<size_t>(running) * sizeof(uint32_t),
                                  nullptr, GL_DYNAMIC_DRAW);

    // Optional per-instance colors (4 bytes, RGBA8 packed in a uint32). A
    // dummy entry keeps the binding valid for files without the section.
    out->hasColors = model.hasColors();
    {
        const size_t colorEntries = out->hasColors ? model.instanceCount() : 1;
        out->colorSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                    colorEntries * sizeof(uint32_t),
                                    out->hasColors ? model.colorData() : nullptr,
                                    GL_STATIC_DRAW);
    }

    // Ring of cull outputs. Each slot owns its own count and command buffer
    // so that the CPU can read back an older frame while the GPU is still
    // working on a newer one. Only `instanceCount` is mutated at runtime and
    // it is zeroed by the reset shader before every cull dispatch.
    out->countSlotBytes = std::max<size_t>(1, model.geometryCount()) * sizeof(uint32_t);
    for (int s = 0; s < UploadedBuffers::kFrameRingSlots; ++s)
    {
        out->countSsbo[s] = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                        out->countSlotBytes, nullptr, GL_DYNAMIC_DRAW);
        out->commandSsbo[s] = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                          commands.size() * sizeof(DrawElementsIndirectCommand),
                                          commands.empty() ? nullptr : commands.data(), GL_DYNAMIC_DRAW);
    }
    out->pickCountSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     out->countSlotBytes, nullptr, GL_DYNAMIC_DRAW);
    out->pickCommandSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                       commands.size() * sizeof(DrawElementsIndirectCommand),
                                       commands.empty() ? nullptr : commands.data(), GL_DYNAMIC_DRAW);

    out->geometrySsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   geomRecords.size() * sizeof(GeometryRecord),
                                   geomRecords.empty() ? nullptr : geomRecords.data(), GL_STATIC_DRAW);
    out->geomOffsetSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                     geomOffsets.size() * sizeof(uint32_t),
                                     geomOffsets.empty() ? nullptr : geomOffsets.data(), GL_STATIC_DRAW);

    // Spatial tile table + per-frame visibility flags. The tile record has
    // the byte layout of the shader's TileRecord, so the mapped bytes go
    // straight to the GPU.
    //
    // Both buffers always exist with at least one entry: accessing an SSBO
    // binding that has no buffer bound is undefined behaviour, and the cull
    // shader branches on a uniform rather than on tiles.length() precisely
    // so that files without a tile table never read an unbound block.
    out->tileCount = model.tileCount();
    if (out->tileCount > 0)
        out->tileSize = model.tileData()[0].instanceCount;
    {
        const size_t tileEntries = std::max<size_t>(1, out->tileCount);
        out->tileSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   tileEntries * sizeof(fvm::TileRecord),
                                   out->tileCount > 0 ? model.tileData() : nullptr,
                                   GL_STATIC_DRAW);
        out->tileVisibleSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                          tileEntries * sizeof(uint32_t),
                                          nullptr, GL_DYNAMIC_DRAW);
    }
    // Activation flags: one uint per tile, zero-initialized. Written every
    // frame with glBufferSubData and read by the cull shader through binding
    // 8. This used to be capped at 1024 entries (the old uniform array
    // limit); any tile beyond 1024 then had no activation gate at all, which
    // silently disabled progressive streaming for large tile tables.
    out->tileActivationSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                         std::max<size_t>(1, out->tileCount) * sizeof(uint32_t),
                                         nullptr, GL_DYNAMIC_DRAW);

    // Per-tile occlusion proxies. One always-allocated dummy keeps the
    // binding valid for files from before the section existed.
    out->proxyCount = model.proxyCount();
    out->proxySsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                std::max<size_t>(1, out->proxyCount) * sizeof(fvm::ProxyBox),
                                out->proxyCount > 0 ? model.proxyData() : nullptr,
                                GL_STATIC_DRAW);

    // LOD classification counters: one uint per geometry, cleared by the
    // reset pass each frame.
    out->lodCountSsbo = makeBuffer(g, GL_SHADER_STORAGE_BUFFER,
                                   std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t),
                                   nullptr, GL_DYNAMIC_DRAW);

    // Exact accounting of every byte we asked the driver to allocate. This
    // is the authoritative device-memory metric on iGPUs (no NVX/ATI
    // reporting) and a cross-check against the VRAM probe elsewhere.
    out->glBufferBytes =
        model.positionBytes() + model.normalBytes() + model.indexBytes() +
        model.instanceBytes() +
        (out->hasColors ? model.instanceCount() : 1) * sizeof(uint32_t) +
        static_cast<uint64_t>(running) * sizeof(uint32_t) +
        (1ull + UploadedBuffers::kFrameRingSlots) *
            (out->countSlotBytes + commands.size() * sizeof(DrawElementsIndirectCommand)) +
        geomRecords.size() * sizeof(GeometryRecord) +
        geomOffsets.size() * sizeof(uint32_t) +
        std::max<size_t>(1, out->tileCount) * (sizeof(fvm::TileRecord) + sizeof(uint32_t)) +
        std::max<size_t>(1, out->tileCount) * sizeof(uint32_t) +
        std::max<size_t>(1, out->proxyCount) * sizeof(fvm::ProxyBox) +
        std::max<size_t>(1, out->geometryCount) * sizeof(uint32_t);

    if (error) error->clear();
    return true;
}

} // namespace gpu
