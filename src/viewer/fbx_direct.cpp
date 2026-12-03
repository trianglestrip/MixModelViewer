// fbx_direct - naive "FBX as loaded" baseline renderer for benchmarking.
//
// Purpose: measure the plainest possible FBX viewing path with the same
// camera framing, window size and measurement window as fvm_viewer, so the
// FVM conversion pipeline has an honest like-for-like baseline.
//
// Path: ufbx parse (single threaded, no thread pool) -> per-node
// triangulation -> world-space bake into one interleaved float32 VBO
// (24 B/vertex: position + normal) -> one static DrawArraysIndirectCommand
// per baked mesh -> a single glMultiDrawArraysIndirect call per frame.
//
// Deliberately absent: geometry dedup, quantization (8 B/vertex), compact
// lists, frustum / occlusion culling, progressive scheduling, mmap. Every
// baked instance carries its own copy of the mesh - exactly what a minimal
// FBX viewer produces.
//
// Usage:
//   fbx_direct <model.fbx> [--benchmark <seconds>] [--orbit-distance-scale <f>]
//              [--instances <count>]

#include "gl_core.h"

#include <osg/GraphicsContext>
#include <osg/Timer>
#include <osgGA/EventQueue>
#include <osgGA/GUIEventAdapter>
#include <osgViewer/GraphicsWindow>

#include <ufbx.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <vector>

namespace {

// 16 bytes, the stride glMultiDrawArraysIndirect(GL_TRIANGLES, ...) expects
// from the bound GL_DRAW_INDIRECT_BUFFER.
struct DrawArraysIndirectCommand
{
    uint32_t count;
    uint32_t instanceCount;
    uint32_t first;
    uint32_t baseInstance;
};
static_assert(sizeof(DrawArraysIndirectCommand) == 16);

struct Vec3 { float x, y, z; };

Vec3 normalize(Vec3 v)
{
    const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z) + 1e-8f;
    return {v.x / len, v.y / len, v.z / len};
}

Vec3 cross(Vec3 a, Vec3 b)
{
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// Column-major matrices, matching GLSL uniform layout.
void perspective(float fovy, float aspect, float nearPlane, float farPlane, float m[16])
{
    const float f = 1.0f / std::tan(fovy * 0.5f);
    std::memset(m, 0, sizeof(float) * 16);
    m[0] = f / aspect;
    m[5] = f;
    m[10] = (farPlane + nearPlane) / (nearPlane - farPlane);
    m[11] = -1.0f;
    m[14] = 2.0f * farPlane * nearPlane / (nearPlane - farPlane);
}

void lookAt(Vec3 eye, Vec3 center, Vec3 up, float m[16])
{
    const Vec3 f = normalize({center.x - eye.x, center.y - eye.y, center.z - eye.z});
    const Vec3 s = normalize(cross(f, up));
    const Vec3 u = cross(s, f);
    m[0] = s.x; m[1] = u.x; m[2] = -f.x; m[3] = 0.0f;
    m[4] = s.y; m[5] = u.y; m[6] = -f.y; m[7] = 0.0f;
    m[8] = s.z; m[9] = u.z; m[10] = -f.z; m[11] = 0.0f;
    m[12] = -dot(s, eye);
    m[13] = -dot(u, eye);
    m[14] = dot(f, eye);
    m[15] = 1.0f;
}

void multiply(const float a[16], const float b[16], float out[16])
{
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r)
        {
            float sum = 0.0f;
            for (int k = 0; k < 4; ++k) sum += a[k * 4 + r] * b[c * 4 + k];
            out[c * 4 + r] = sum;
        }
}

// The mesh-reading helpers below mirror the converter's
// (src/converter/main.cpp) - including the index-space semantics: ufbx
// attribute `indices[]` are corner-space (indexed up to num_indices), so
// both take the per-corner index directly.

ufbx_vec3 getPosition(const ufbx_mesh* mesh, uint32_t corner)
{
    if (mesh->vertex_position.exists && mesh->vertex_position.indices.count > corner)
        return mesh->vertex_position.values[mesh->vertex_position.indices[corner]];
    if (mesh->vertex_indices.count > corner)
        return mesh->vertices[mesh->vertex_indices[corner]];
    return ufbx_vec3{0, 0, 0};
}

ufbx_vec3 getNormal(const ufbx_mesh* mesh, uint32_t corner)
{
    if (mesh->vertex_normal.exists && mesh->vertex_normal.indices.count > corner)
        return mesh->vertex_normal.values[mesh->vertex_normal.indices[corner]];
    return ufbx_vec3{0, 1, 0};
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr,
            "Usage: fbx_direct <model.fbx> [--benchmark <seconds>] "
            "[--orbit-distance-scale <f>] [--instances <count>]\n");
        return 1;
    }

    const std::string modelPath = argv[1];
    const int width = 1280, height = 720;
    double benchmarkSeconds = 0.0;
    float orbitDistanceScale = 1.0f;
    size_t requestedInstances = 0;
    for (int i = 2; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--benchmark" && i + 1 < argc) benchmarkSeconds = std::atof(argv[++i]);
        else if (arg == "--orbit-distance-scale" && i + 1 < argc)
            orbitDistanceScale = static_cast<float>(std::atof(argv[++i]));
        else if (arg == "--instances" && i + 1 < argc)
            requestedInstances = std::strtoull(argv[++i], nullptr, 10);
    }

    // ---------------------------------------------------------------------------
    // Phase 1: parse. Single thread, no ufbx thread pool - the naive path.
    // ---------------------------------------------------------------------------
    const auto t0 = std::chrono::high_resolution_clock::now();
    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.ignore_animation = true;
    opts.ignore_embedded = true;
    opts.ignore_missing_external_files = true;
    ufbx_error error;
    ufbx_scene* scene = ufbx_load_file(modelPath.c_str(), &opts, &error);
    if (!scene)
    {
        std::fprintf(stderr, "[fbx_direct] FBX load failed: %s\n",
                     error.description.data ? error.description.data : "unknown");
        return 2;
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    const double parseMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // ---------------------------------------------------------------------------
    // Phase 2: extract + world bake. One pass over the node list, no dedup:
    // every node with a mesh gets its own copy of the triangulated geometry,
    // transformed to world space. This mirrors what the converter's instance
    // stage builds, minus the geometry sharing that makes FVM compact.
    // ---------------------------------------------------------------------------
    std::vector<const ufbx_node*> meshNodes;
    meshNodes.reserve(scene->nodes.count);
    for (size_t n = 0; n < scene->nodes.count; ++n)
    {
        const ufbx_node* node = scene->nodes[n];
        if (node->mesh && node->mesh->num_indices > 0) meshNodes.push_back(node);
    }
    const size_t sourceCount = meshNodes.size();
    if (sourceCount == 0)
    {
        std::fprintf(stderr, "[fbx_direct] no meshes found in %s\n", modelPath.c_str());
        ufbx_free_scene(scene);
        return 3;
    }
    // --instances replicates the source nodes in order, cycling like the
    // converter's instance stage does, so synthetic stress scenes stay
    // comparable across the two executables.
    const size_t instanceTotal = requestedInstances > 0 ? requestedInstances : sourceCount;

    // Pre-count triangle corners per source to reserve the interleaved array
    // once (310k instances x 36 corners would otherwise realloc ~28 times).
    std::vector<uint32_t> sourceCorners(sourceCount);
    for (size_t s = 0; s < sourceCount; ++s)
    {
        const ufbx_mesh* mesh = meshNodes[s]->mesh;
        uint32_t triangles = 0;
        for (size_t f = 0; f < mesh->faces.count; ++f)
            if (mesh->faces[f].num_indices >= 3)
                triangles += mesh->faces[f].num_indices - 2;
        sourceCorners[s] = triangles * 3;
    }
    size_t reserveCorners = 0;
    for (size_t s = 0; s < sourceCount; ++s)
        reserveCorners += size_t(sourceCorners[s]) * (instanceTotal / sourceCount + 1);
    std::vector<float> interleaved;
    interleaved.reserve(reserveCorners * 6);

    std::vector<DrawArraysIndirectCommand> commands;
    commands.reserve(instanceTotal);

    // Translation-only scene bounds, matching the converter's header AABB
    // definition so the camera framing formulas produce identical cameras in
    // fvm_viewer and fbx_direct.
    float boundsMin[3] = {1e30f, 1e30f, 1e30f};
    float boundsMax[3] = {-1e30f, -1e30f, -1e30f};

    std::vector<uint32_t> triScratch(256);
    for (size_t i = 0; i < instanceTotal; ++i)
    {
        const ufbx_node* node = meshNodes[i % sourceCount];
        const ufbx_mesh* mesh = node->mesh;
        const ufbx_matrix m = node->geometry_to_world;

        const float tx = static_cast<float>(m.cols[3].x);
        const float ty = static_cast<float>(m.cols[3].y);
        const float tz = static_cast<float>(m.cols[3].z);
        boundsMin[0] = std::min(boundsMin[0], tx);
        boundsMin[1] = std::min(boundsMin[1], ty);
        boundsMin[2] = std::min(boundsMin[2], tz);
        boundsMax[0] = std::max(boundsMax[0], tx);
        boundsMax[1] = std::max(boundsMax[1], ty);
        boundsMax[2] = std::max(boundsMax[2], tz);

        const uint32_t firstVertex = static_cast<uint32_t>(interleaved.size() / 6);
        for (size_t f = 0; f < mesh->faces.count; ++f)
        {
            const ufbx_face face = mesh->faces[f];
            if (face.num_indices < 3) continue;
            const size_t needed = (face.num_indices - 2) * 3;
            if (triScratch.size() < needed) triScratch.resize(needed);
            // ufbx_triangulate_face returns the number of TRIANGLES, each 3
            // indices into corner space (see the converter note about the
            // ngon-truncation and fallback-dereference bugs this replicates
            // fixed).
            uint32_t emitted = ufbx_triangulate_face(
                triScratch.data(), triScratch.size(), mesh, face);
            if (emitted == 0)
            {
                // Corner-space fan fallback, matching the converter.
                const uint32_t fanTris = face.num_indices - 2;
                for (uint32_t k = 0; k < fanTris; ++k)
                {
                    triScratch[(k + 0) * 3 + 0] = face.index_begin + 0;
                    triScratch[(k + 0) * 3 + 1] = face.index_begin + k + 1;
                    triScratch[(k + 0) * 3 + 2] = face.index_begin + k + 2;
                }
                emitted = fanTris;
            }
            const uint32_t used = emitted * 3;
            for (uint32_t t = 0; t + 2 < used; t += 3)
            {
                for (int k = 0; k < 3; ++k)
                {
                    const uint32_t corner = triScratch[t + k];
                    const ufbx_vec3 p = getPosition(mesh, corner);
                    const ufbx_vec3 n = getNormal(mesh, corner);
                    const float px = static_cast<float>(p.x);
                    const float py = static_cast<float>(p.y);
                    const float pz = static_cast<float>(p.z);

                    // Full geometry-to-world transform for the position.
                    const float wx = static_cast<float>(m.cols[0].x * p.x + m.cols[1].x * p.y + m.cols[2].x * p.z + m.cols[3].x);
                    const float wy = static_cast<float>(m.cols[0].y * p.x + m.cols[1].y * p.y + m.cols[2].y * p.z + m.cols[3].y);
                    const float wz = static_cast<float>(m.cols[0].z * p.x + m.cols[1].z * p.y + m.cols[2].z * p.z + m.cols[3].z);

                    // Rotation part only for the normal, then renormalize -
                    // the same treatment the FVM shader applies via its
                    // instance quaternion + uniform scale.
                    float nx = static_cast<float>(m.cols[0].x * n.x + m.cols[1].x * n.y + m.cols[2].x * n.z);
                    float ny = static_cast<float>(m.cols[0].y * n.x + m.cols[1].y * n.y + m.cols[2].y * n.z);
                    float nz = static_cast<float>(m.cols[0].z * n.x + m.cols[1].z * n.y + m.cols[2].z * n.z);
                    const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (nl > 1e-8f) { nx /= nl; ny /= nl; nz /= nl; }
                    else { nx = 0.0f; ny = 1.0f; nz = 0.0f; }

                    interleaved.push_back(wx);
                    interleaved.push_back(wy);
                    interleaved.push_back(wz);
                    interleaved.push_back(nx);
                    interleaved.push_back(ny);
                    interleaved.push_back(nz);
                }
            }
        }
        const uint32_t vertexCount =
            static_cast<uint32_t>(interleaved.size() / 6) - firstVertex;
        commands.push_back({vertexCount, 1u, firstVertex, 0u});
    }
    ufbx_free_scene(scene);
    const size_t bakedVertices = interleaved.size() / 6;
    const auto t2 = std::chrono::high_resolution_clock::now();
    const double bakeMs = std::chrono::duration<double, std::milli>(t2 - t1).count();

    // ---------------------------------------------------------------------------
    // Phase 3: GL context + upload.
    // ---------------------------------------------------------------------------
    osg::ref_ptr<osg::GraphicsContext::Traits> traits = new osg::GraphicsContext::Traits;
    traits->x = 60;
    traits->y = 60;
    traits->width = width;
    traits->height = height;
    traits->windowDecoration = true;
    traits->doubleBuffer = true;
    traits->vsync = false;
    traits->glContextVersion = "4.6";
    traits->glContextFlags = 0x02;          // WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB
    traits->glContextProfileMask = 0x01;    // WGL_CONTEXT_CORE_PROFILE_BIT_ARB
    traits->depth = 24;

    osg::ref_ptr<osg::GraphicsContext> gc =
        osg::GraphicsContext::createGraphicsContext(traits.get());
    if (!gc.valid())
    {
        std::fprintf(stderr, "[fbx_direct] failed to create OpenGL 4.6 context\n");
        return 4;
    }
    gc->realize();
    gc->makeCurrent();
    if (!gc->getState()) return 5;
    osg::RenderInfo ri(gc->getState(), nullptr);
    osg::GLExtensions* g = gpu::gl(ri);
    if (!g || !g->glMultiDrawArraysIndirect)
    {
        std::fprintf(stderr, "[fbx_direct] GL 4.6 multi-draw entry points unavailable\n");
        return 5;
    }
    std::printf("[fbx_direct] GL: %s\n",
                reinterpret_cast<const char*>(::glGetString(GL_VERSION)));

    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_LESS);
    ::glDisable(GL_CULL_FACE);

    const gpu::GpuMemoryInfo beforeUpload = gpu::probeGpuMemory(g);

    const auto t3 = std::chrono::high_resolution_clock::now();

    unsigned int vao = 0, vbo = 0, cmdBuf = 0;
    g->glGenVertexArrays(1, &vao);
    g->glGenBuffers(1, &vbo);
    g->glGenBuffers(1, &cmdBuf);

    const GLsizeiptr vboBytes = static_cast<GLsizeiptr>(interleaved.size() * sizeof(float));
    const GLsizeiptr cmdBytes = static_cast<GLsizeiptr>(commands.size() * sizeof(DrawArraysIndirectCommand));

    g->glBindBuffer(GL_ARRAY_BUFFER, vbo);
    g->glBufferData(GL_ARRAY_BUFFER, vboBytes, interleaved.data(), GL_STATIC_DRAW);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cmdBuf);
    g->glBufferData(GL_DRAW_INDIRECT_BUFFER, cmdBytes, commands.data(), GL_STATIC_DRAW);
    g->glBindBuffer(GL_ARRAY_BUFFER, 0);
    g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);

    g->glBindVertexArray(vao);
    g->glBindBuffer(GL_ARRAY_BUFFER, vbo);
    // Interleaved 24 B/vertex: position at offset 0, normal at offset 12.
    g->glEnableVertexAttribArray(0);
    g->glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void*>(0));
    g->glEnableVertexAttribArray(1);
    g->glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<void*>(12));
    g->glBindVertexArray(0);

    // Shaders: the baseline vertex stage + the shared fragment stage. The
    // shader directory is baked next to the executable by the build.
    std::string shaderError;
    const std::string shaderDir = FVM_SHADER_DIR;
    unsigned int vert = 0, frag = 0, program = 0;
    {
        const std::string vertPath = shaderDir + "/direct.vert.glsl";
        const std::string fragPath = shaderDir + "/instance.frag.glsl";
        FILE* vf = std::fopen(vertPath.c_str(), "rb");
        FILE* ff = std::fopen(fragPath.c_str(), "rb");
        if (!vf || !ff)
        {
            std::fprintf(stderr, "[fbx_direct] cannot open shaders in %s\n", shaderDir.c_str());
            if (vf) std::fclose(vf);
            if (ff) std::fclose(ff);
            return 6;
        }
        std::string vertSrc, fragSrc;
        char buf[4096];
        size_t got;
        while ((got = std::fread(buf, 1, sizeof(buf), vf)) > 0) vertSrc.append(buf, got);
        while ((got = std::fread(buf, 1, sizeof(buf), ff)) > 0) fragSrc.append(buf, got);
        std::fclose(vf);
        std::fclose(ff);
        if (!gpu::compileShader(g, GL_VERTEX_SHADER, vertSrc.c_str(), &vert, &shaderError) ||
            !gpu::compileShader(g, GL_FRAGMENT_SHADER, fragSrc.c_str(), &frag, &shaderError) ||
            !gpu::linkProgram(g, vert, frag, &program, &shaderError))
        {
            std::fprintf(stderr, "[fbx_direct] shader setup failed: %s\n", shaderError.c_str());
            return 6;
        }
    }
    // Make sure the upload is complete before timing stops: this measures
    // "data resident on the device", not just driver-queued copies.
    ::glFinish();
    const auto t4 = std::chrono::high_resolution_clock::now();
    const double uploadMs = std::chrono::duration<double, std::milli>(t4 - t3).count();
    const gpu::GpuMemoryInfo afterUpload = gpu::probeGpuMemory(g);

    // Keep the CPU-side copy alive during upload accounting only; the GL
    // buffer holds the data from here on.
    interleaved.clear();
    interleaved.shrink_to_fit();

    const uint64_t glBufferBytes =
        static_cast<uint64_t>(vboBytes) + static_cast<uint64_t>(cmdBytes);

    // Camera framing: identical formulas to fvm_viewer (header AABB center,
    // half-diagonal radius, 2.5x default distance, 0.9 rad vertical fov).
    const Vec3 center = {
        (boundsMin[0] + boundsMax[0]) * 0.5f,
        (boundsMin[1] + boundsMax[1]) * 0.5f,
        (boundsMin[2] + boundsMax[2]) * 0.5f
    };
    const float radius = 0.5f * std::sqrt(
        (boundsMax[0] - boundsMin[0]) * (boundsMax[0] - boundsMin[0]) +
        (boundsMax[1] - boundsMin[1]) * (boundsMax[1] - boundsMin[1]) +
        (boundsMax[2] - boundsMin[2]) * (boundsMax[2] - boundsMin[2]));

    float orbitYaw = 0.0f;
    float orbitPitch = 0.35f;
    float orbitDistance = std::max(radius * 2.5f * orbitDistanceScale, 1.0f);
    Vec3 focus = center;
    bool dragging = false;
    bool dragMoved = false;
    float lastX = 0.0f, lastY = 0.0f;
    bool done = false;

    osgViewer::GraphicsWindow* window =
        dynamic_cast<osgViewer::GraphicsWindow*>(gc.get());
    osgGA::EventQueue* events = window ? window->getEventQueue() : nullptr;

    auto processEvents = [&]() {
        if (!events) return;
        events->frame(osg::Timer::instance()->time_s());
        osgGA::EventQueue::Events list;
        events->takeEvents(list);
        for (const osg::ref_ptr<osgGA::Event>& event : list)
        {
            osgGA::GUIEventAdapter* ev = dynamic_cast<osgGA::GUIEventAdapter*>(event.get());
            if (!ev) continue;
            switch (ev->getEventType())
            {
            case osgGA::GUIEventAdapter::PUSH:
                dragging = true; dragMoved = false;
                lastX = ev->getX(); lastY = ev->getY();
                break;
            case osgGA::GUIEventAdapter::DRAG:
                if (dragging)
                {
                    const float dx = ev->getX() - lastX;
                    const float dy = ev->getY() - lastY;
                    if (std::fabs(dx) + std::fabs(dy) > 1.0f) dragMoved = true;
                    orbitYaw -= dx * 0.006f;
                    orbitPitch = std::max(-1.5f, std::min(1.5f, orbitPitch + dy * 0.006f));
                    lastX = ev->getX(); lastY = ev->getY();
                }
                break;
            case osgGA::GUIEventAdapter::RELEASE:
                dragging = false;
                (void)dragMoved;
                break;
            case osgGA::GUIEventAdapter::SCROLL:
                if (ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_UP)
                    orbitDistance *= 0.88f;
                else if (ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_DOWN)
                    orbitDistance *= 1.14f;
                orbitDistance = std::max(orbitDistance, radius * 0.01f);
                break;
            case osgGA::GUIEventAdapter::KEYDOWN:
                if (ev->getKey() == osgGA::GUIEventAdapter::KEY_Escape) done = true;
                break;
            default:
                break;
            }
        }
    };

    std::printf("[fbx_direct] baked: instances=%zu drawCommands=%zu vertices=%zu "
                "vbo=%.1f MB commands=%.1f MB gl-buffer=%.1f MB\n",
                instanceTotal, commands.size(), bakedVertices,
                static_cast<double>(vboBytes) / (1024.0 * 1024.0),
                static_cast<double>(cmdBytes) / (1024.0 * 1024.0),
                static_cast<double>(glBufferBytes) / (1024.0 * 1024.0));
    std::printf("[fbx_direct] load: parse=%.1f ms bake=%.1f ms upload=%.1f ms total=%.1f ms\n",
                parseMs, bakeMs, uploadMs, parseMs + bakeMs + uploadMs);
    if (beforeUpload.available && beforeUpload.usedMb >= 0.0)
        std::printf("[fbx_direct] vram: %s before=%.1f/%.1f MB after=%.1f/%.1f MB "
                    "(used/free, delta=%.1f MB)\n",
                    beforeUpload.backend.c_str(),
                    beforeUpload.usedMb, beforeUpload.freeMb,
                    afterUpload.usedMb, afterUpload.freeMb,
                    afterUpload.usedMb - beforeUpload.usedMb);
    else if (beforeUpload.available)
        // ATI_meminfo reports only a free value; report the free-space drop.
        std::printf("[fbx_direct] vram: %s free before=%.1f MB after=%.1f MB "
                    "(drop=%.1f MB; no used/total on this backend)\n",
                    beforeUpload.backend.c_str(),
                    beforeUpload.freeMb, afterUpload.freeMb,
                    beforeUpload.freeMb - afterUpload.freeMb);
    else
        std::printf("[fbx_direct] vram: unavailable (shared-memory iGPU); "
                    "gl-buffer bytes are the memory metric\n");

    const auto benchStart = std::chrono::high_resolution_clock::now();
    std::vector<double> frameTimes;
    size_t frameIndex = 0;
    size_t totalFrames = 0;
    double hudAccum = 0.0;
    double drawAccum = 0.0;
    double totalDrawMs = 0.0;
    float view[16], proj[16], viewProj[16];
    Vec3 eye = center;

    while (!done)
    {
        const auto frameStart = std::chrono::high_resolution_clock::now();
        processEvents();
        gc->makeCurrent();

        eye = {
            focus.x + orbitDistance * std::cos(orbitPitch) * std::sin(orbitYaw),
            focus.y + orbitDistance * std::cos(orbitPitch) * std::cos(orbitYaw),
            focus.z + orbitDistance * std::sin(orbitPitch)
        };
        lookAt(eye, focus, {0, 0, 1}, view);
        perspective(0.9f, static_cast<float>(width) / height, 0.1f,
                    std::max(radius * 20.0f, 100.0f), proj);
        multiply(proj, view, viewProj);

        ::glViewport(0, 0, width, height);
        ::glClearColor(0.055f, 0.065f, 0.085f, 1.0f);
        ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        const auto drawStart = std::chrono::high_resolution_clock::now();
        g->glUseProgram(program);
        g->glUniformMatrix4fv(g->glGetUniformLocation(program, "uViewProj"),
                              1, GL_FALSE, viewProj);
        g->glUniform3f(g->glGetUniformLocation(program, "uCameraPos"),
                       eye.x, eye.y, eye.z);
        g->glUniform1ui(g->glGetUniformLocation(program, "uSelectedId"), 0xffffffffu);
        g->glBindVertexArray(vao);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cmdBuf);
        // The whole baseline is a single multi-draw; static commands, no
        // culling, no per-frame GPU work before it.
        g->glMultiDrawArraysIndirect(GL_TRIANGLES, nullptr,
                                     static_cast<GLsizei>(commands.size()), 16);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        g->glBindVertexArray(0);
        g->glUseProgram(0);
        gc->swapBuffers();
        const double drawMs = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - drawStart).count();

        const double frameMs = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - frameStart).count();
        hudAccum += frameMs;
        drawAccum += drawMs;
        totalDrawMs += drawMs;
        ++totalFrames;
        frameTimes.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - benchStart).count());
        ++frameIndex;

        if (hudAccum > 1000.0)
        {
            std::printf("[hud] fps=%.1f draw=%.3fms drawCalls=%zu\n",
                        1000.0 / (hudAccum / static_cast<double>(frameIndex)),
                        drawAccum / static_cast<double>(frameIndex),
                        commands.size());
            hudAccum = 0.0;
            drawAccum = 0.0;
            frameIndex = 0;
        }

        if (benchmarkSeconds > 0.0 && frameTimes.back() >= benchmarkSeconds * 1000.0) break;
    }

    if (frameTimes.size() > 2)
    {
        std::vector<double> intervals;
        intervals.reserve(frameTimes.size() - 1);
        for (size_t i = 1; i < frameTimes.size(); ++i)
            intervals.push_back(frameTimes[i] - frameTimes[i - 1]);
        std::sort(intervals.begin(), intervals.end());
        const double sum = std::accumulate(intervals.begin(), intervals.end(), 0.0);
        const double mean = sum / intervals.size();
        double var = 0.0;
        for (double v : intervals) var += (v - mean) * (v - mean);
        std::printf("[fbx_direct] frames=%zu average=%.3f ms (%.1f fps) "
                    "p50=%.3f p95=%.3f p99=%.3f stddev=%.3f\n",
                    frameTimes.size(), mean, 1000.0 / mean,
                    intervals[intervals.size() / 2],
                    intervals[static_cast<size_t>(intervals.size() * 0.95)],
                    intervals[static_cast<size_t>(intervals.size() * 0.99)],
                    std::sqrt(var / intervals.size()));
        std::printf("[fbx_direct] draw=%.3f ms drawCalls=%zu\n",
                    totalFrames ? totalDrawMs / static_cast<double>(totalFrames) : 0.0,
                    commands.size());
    }

    g->glDeleteProgram(program);
    g->glDeleteShader(vert);
    g->glDeleteShader(frag);
    g->glDeleteBuffers(1, &vbo);
    g->glDeleteBuffers(1, &cmdBuf);
    g->glDeleteVertexArrays(1, &vao);
    return 0;
}
