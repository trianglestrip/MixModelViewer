// fbx_viewer - naive "FBX as loaded" baseline renderer for benchmarking.
//
// Purpose: measure the plainest possible FBX viewing path with the same
// camera framing, window size and measurement window as fvm_viewer, so the
// FVM conversion pipeline has an honest like-for-like baseline.
//
// Path: ufbx parse (single threaded, no thread pool) -> per-node
// triangulation -> world-space bake into one interleaved float32 VBO
// (48 B/vertex: position + normal + base color + roughness/metalness) -> one static DrawArraysIndirectCommand
// per baked mesh -> a single glMultiDrawArraysIndirect call per frame.
//
// Deliberately absent: geometry dedup, quantization (8 B/vertex), compact
// lists, frustum / occlusion culling, progressive scheduling, mmap. Every
// baked instance carries its own copy of the mesh - exactly what a minimal
// FBX viewer produces.
//
// Usage:
//   fbx_viewer [<model.fbx>] [--ui] [--benchmark <seconds>]
//              [--orbit-distance-scale <f>] [--instances <count>]
// The ImGui UI is on by default: with no argument the window starts empty
// and the "Open FBX..." button picks the model (press O for the same dialog
// any time, ESC quits). --no-ui runs the plain CLI viewport.

#include <windows.h>
#include <commdlg.h>

#include "gl_core.h"
#include "viewer_common.h"

#include <osg/GraphicsContext>
#include <osg/Timer>
#include <osgGA/EventQueue>
#include <osgGA/GUIEventAdapter>
#include <osgViewer/GraphicsWindow>
#include <osgViewer/api/Win32/GraphicsWindowWin32>

#include <imgui.h>
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"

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

extern "C" {
    // Same discrete-GPU preference exports as fvm_viewer: without them this
    // exe lands on the integrated GPU, whose SSBO binding limit (16) rejects
    // instance.frag's bindings 15/16 at compile time.
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 0x00000001;
}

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


// forward declaration from backends/imgui_impl_win32.cpp (same as fvm_viewer)
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(
    HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

WNDPROC g_prevWndProcFbxViewer = nullptr;

// ImGui gets every message first; swallow what it captures so HUD clicks do
// not also orbit the camera (same contract as fvm_viewer's viewerWndProc).
LRESULT WINAPI fbxViewerWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam);
    const ImGuiIO* io = ImGui::GetCurrentContext() ? &ImGui::GetIO() : nullptr;
    if (io)
    {
        switch (msg)
        {
        case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP:
        case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEMOVE: case WM_MOUSEWHEEL:
            if (io->WantCaptureMouse) return 0;
            break;
        case WM_KEYDOWN: case WM_KEYUP: case WM_CHAR:
            if (io->WantCaptureKeyboard) return 0;
            break;
        default:
            break;
        }
    }
    return CallWindowProcW(g_prevWndProcFbxViewer, hWnd, msg, wParam, lParam);
}

// Native open-file dialog (FBX filter). Returns false on cancel.
bool pickFbxFile(std::string& outPath)
{
    wchar_t fileName[MAX_PATH] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.lpstrFilter = L"FBX files (*.fbx)\0*.fbx\0All files (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrFile = fileName;
    ofn.nMaxFile = MAX_PATH;
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR | OFN_HIDEREADONLY;
    ofn.lpstrTitle = L"Open FBX model";
    if (!GetOpenFileNameW(&ofn)) return false;
    const int bytes = WideCharToMultiByte(CP_UTF8, 0, fileName, -1, nullptr, 0, nullptr, nullptr);
    if (bytes <= 0) return false;
    outPath.assign(static_cast<size_t>(bytes - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, fileName, -1, outPath.data(), bytes, nullptr, nullptr);
    return true;
}

int main(int argc, char** argv)
{
    const int width = 1280, height = 720;
    double benchmarkSeconds = 0.0;
    float orbitDistanceScale = 1.0f;
    size_t requestedInstances = 0;
    std::string modelPath;
    bool uiMode = true; // ImGui picker on by default; --no-ui disables
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--ui" || arg == "-ui") uiMode = true;
        else if (arg == "--no-ui") uiMode = false;
        if (arg == "--benchmark" && i + 1 < argc) benchmarkSeconds = std::atof(argv[++i]);
        else if (arg == "--orbit-distance-scale" && i + 1 < argc)
            orbitDistanceScale = static_cast<float>(std::atof(argv[++i]));
        else if (arg == "--instances" && i + 1 < argc)
            requestedInstances = std::strtoull(argv[++i], nullptr, 10);
        else if (!arg.empty() && arg[0] != '-' && modelPath.empty())
            modelPath = arg;
    }
    // No positional model: start empty; the UI's "Open FBX..." button (or
    // the O key) is how a file gets picked - never an auto-popup dialog.
    if (modelPath.empty())
        std::printf("[fbx_viewer] no model loaded; use Open FBX... (or press O)\n");

    std::vector<float> interleaved;
    std::vector<DrawArraysIndirectCommand> commands;
    float boundsMin[3] = {1e30f, 1e30f, 1e30f};
    float boundsMax[3] = {-1e30f, -1e30f, -1e30f};
    size_t bakedVertices = 0;
    bool hasTransparency = false;
    double parseMs = 0.0, bakeMs = 0.0;
    auto loadAndBake = [&](const std::string& loadPath) -> bool {
    // Phase 1: parse. Single thread, no ufbx thread pool - the naive path.
    // ---------------------------------------------------------------------------
    const auto t0 = std::chrono::high_resolution_clock::now();
    ufbx_load_opts opts = {};
    opts.generate_missing_normals = true;
    opts.ignore_animation = true;
    opts.ignore_embedded = true;
    opts.ignore_missing_external_files = true;
    ufbx_error error;
    ufbx_scene* scene = ufbx_load_file(loadPath.c_str(), &opts, &error);
    if (!scene)
    {
        std::fprintf(stderr, "[fbx_viewer] FBX load failed: %s\n",
                     error.description.data ? error.description.data : "unknown");
        return false;
    }
    const auto t1 = std::chrono::high_resolution_clock::now();
    parseMs = std::chrono::duration<double, std::milli>(t1 - t0).count();

    // ---------------------------------------------------------------------------
    // Phase 2: extract + world bake. One pass over the node list, no dedup:
    // every node with a mesh gets its own copy of the triangulated geometry,
    // transformed to world space. This mirrors what the converter's instance
    // stage builds, minus the geometry sharing that makes FVM compact.
    // ---------------------------------------------------------------------------
    // Reload hygiene: drop the previous model's baked data and bounds before
    // filling fresh ones (parse already succeeded, so a failure above leaves
    // the old GPU buffers untouched and still drawable).
    interleaved.clear();
    commands.clear();
    hasTransparency = false;
    boundsMin[0] = boundsMin[1] = boundsMin[2] = 1e30f;
    boundsMax[0] = boundsMax[1] = boundsMax[2] = -1e30f;
    bakedVertices = 0;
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
        std::fprintf(stderr, "[fbx_viewer] no meshes found in %s\n", loadPath.c_str());
        ufbx_free_scene(scene);
        return false;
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
    interleaved.reserve(reserveCorners * 12);

    commands.reserve(instanceTotal);

    // Scene bounds from baked vertex positions (expanded below per corner).
    // NOTE: this used to fold only node translations, which degenerates to
    // radius 0 for single-instance models (ferrari: every part at the origin)
    // and parked the camera inside the geometry - black frame. Vertex bounds
    // match the converter's expanded-AABB framing intent.

    std::vector<uint32_t> triScratch(256);
    for (size_t i = 0; i < instanceTotal; ++i)
    {
        const ufbx_node* node = meshNodes[i % sourceCount];
        const ufbx_mesh* mesh = node->mesh;
        const ufbx_matrix m = node->geometry_to_world;

        const uint32_t firstVertex = static_cast<uint32_t>(interleaved.size() / 12);
        for (size_t f = 0; f < mesh->faces.count; ++f)
        {
            const ufbx_face face = mesh->faces[f];
            if (face.num_indices < 3) continue;
            // Per-face base color from the face's material (same source the
            // converter packs into triColors: PBR base color, else FBX
            // diffuse). Alpha is forced opaque - the baseline has no blending.
            float cr = 0.62f, cg = 0.70f, cb = 0.80f;
            float rough = 0.45f, metal = 0.05f, alpha = 1.0f;
            const ufbx_material* faceMat = nullptr;
            if (mesh->face_material.count > f)
            {
                const int32_t mi = mesh->face_material[f];
                if (mi >= 0 && static_cast<size_t>(mi) < mesh->materials.count)
                    faceMat = mesh->materials[mi];
            }
            else if (mesh->materials.count > 0)
            {
                faceMat = mesh->materials[0];
            }
            if (faceMat)
            {
                if (faceMat->pbr.base_color.has_value)
                {
                    cr = static_cast<float>(faceMat->pbr.base_color.value_vec4.x);
                    cg = static_cast<float>(faceMat->pbr.base_color.value_vec4.y);
                    cb = static_cast<float>(faceMat->pbr.base_color.value_vec4.z);
                }
                else if (faceMat->fbx.diffuse_color.has_value)
                {
                    cr = static_cast<float>(faceMat->fbx.diffuse_color.value_vec4.x);
                    cg = static_cast<float>(faceMat->fbx.diffuse_color.value_vec4.y);
                    cb = static_cast<float>(faceMat->fbx.diffuse_color.value_vec4.z);
                }
                // Surface parameters + opacity (same sources the converter
                // reads; transparency_factor uses the inverse convention).
                if (faceMat->pbr.roughness.has_value)
                    rough = std::clamp(static_cast<float>(faceMat->pbr.roughness.value_real), 0.0f, 1.0f);
                if (faceMat->pbr.metalness.has_value)
                    metal = std::clamp(static_cast<float>(faceMat->pbr.metalness.value_real), 0.0f, 1.0f);
                if (faceMat->pbr.opacity.has_value)
                    alpha = std::clamp(static_cast<float>(faceMat->pbr.opacity.value_real), 0.0f, 1.0f);
                else if (faceMat->fbx.transparency_factor.has_value)
                    alpha = 1.0f - std::clamp(static_cast<float>(faceMat->fbx.transparency_factor.value_real), 0.0f, 1.0f);
            }
            if (alpha < 0.999f) hasTransparency = true;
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
                    boundsMin[0] = std::min(boundsMin[0], wx);
                    boundsMin[1] = std::min(boundsMin[1], wy);
                    boundsMin[2] = std::min(boundsMin[2], wz);
                    boundsMax[0] = std::max(boundsMax[0], wx);
                    boundsMax[1] = std::max(boundsMax[1], wy);
                    boundsMax[2] = std::max(boundsMax[2], wz);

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
                    interleaved.push_back(cr);
                    interleaved.push_back(cg);
                    interleaved.push_back(cb);
                    interleaved.push_back(alpha);
                    interleaved.push_back(rough);
                    interleaved.push_back(metal);
                }
            }
        }
        const uint32_t vertexCount =
            static_cast<uint32_t>(interleaved.size() / 12) - firstVertex;
        commands.push_back({vertexCount, 1u, firstVertex, 0u});
    }
    ufbx_free_scene(scene);
    bakedVertices = interleaved.size() / 12;
    const auto t2 = std::chrono::high_resolution_clock::now();
    bakeMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
    return true;
    };
    if (!modelPath.empty() && !loadAndBake(modelPath)) return 2;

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
        std::fprintf(stderr, "[fbx_viewer] failed to create OpenGL 4.6 context\n");
        return 4;
    }
    gc->realize();
    gc->makeCurrent();
    if (!gc->getState()) return 5;
    osg::RenderInfo ri(gc->getState(), nullptr);
    osg::GLExtensions* g = gpu::gl(ri);
    if (!g || !g->glMultiDrawArraysIndirect)
    {
        std::fprintf(stderr, "[fbx_viewer] GL 4.6 multi-draw entry points unavailable\n");
        return 5;
    }
    std::printf("[fbx_viewer] GL: %s\n",
                reinterpret_cast<const char*>(::glGetString(GL_VERSION)));

    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_LESS);
    ::glDisable(GL_CULL_FACE);

    const gpu::GpuMemoryInfo beforeUpload = gpu::probeGpuMemory(g);

    const auto t3 = std::chrono::high_resolution_clock::now();

    unsigned int vao = 0, vbo = 0, cmdBuf = 0, selectionBuf = 0;
    g->glGenVertexArrays(1, &vao);
    GLsizeiptr vboBytes = 0, cmdBytes = 0;
    auto uploadBaked = [&]() {
        if (vbo) g->glDeleteBuffers(1, &vbo);
        if (cmdBuf) g->glDeleteBuffers(1, &cmdBuf);
        if (selectionBuf) g->glDeleteBuffers(1, &selectionBuf);
        g->glGenBuffers(1, &vbo);
        g->glGenBuffers(1, &cmdBuf);
        g->glGenBuffers(1, &selectionBuf);
        vboBytes = static_cast<GLsizeiptr>(interleaved.size() * sizeof(float));
        cmdBytes = static_cast<GLsizeiptr>(commands.size() * sizeof(DrawArraysIndirectCommand));
        g->glBindBuffer(GL_ARRAY_BUFFER, vbo);
        g->glBufferData(GL_ARRAY_BUFFER, vboBytes, interleaved.data(), GL_STATIC_DRAW);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cmdBuf);
        g->glBufferData(GL_DRAW_INDIRECT_BUFFER, cmdBytes, commands.data(), GL_STATIC_DRAW);
        // Selection mask (binding 11 in instance.frag): all zeros sized to the
        // instance count - vInstanceId indexes it unconditionally, and the
        // baseline never selects anything.
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, selectionBuf);
        g->glBufferData(GL_SHADER_STORAGE_BUFFER,
                        static_cast<GLsizeiptr>(std::max<size_t>(1, commands.size()) * sizeof(uint32_t)),
                        nullptr, GL_STATIC_DRAW);
        g->glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 11, selectionBuf);
        g->glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        g->glBindBuffer(GL_ARRAY_BUFFER, 0);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        g->glBindVertexArray(vao);
        g->glBindBuffer(GL_ARRAY_BUFFER, vbo);
        // Interleaved 48 B/vertex: position at 0, normal at 12, color at 24,
        // roughness at 40, metalness at 44.
        g->glEnableVertexAttribArray(0);
        g->glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 48, reinterpret_cast<void*>(0));
        g->glEnableVertexAttribArray(1);
        g->glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 48, reinterpret_cast<void*>(12));
        g->glEnableVertexAttribArray(2);
        g->glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, 48, reinterpret_cast<void*>(24));
        g->glEnableVertexAttribArray(3);
        g->glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, 48, reinterpret_cast<void*>(40));
        g->glEnableVertexAttribArray(4);
        g->glVertexAttribPointer(4, 1, GL_FLOAT, GL_FALSE, 48, reinterpret_cast<void*>(44));
        g->glBindVertexArray(0);
    };
    uploadBaked();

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
            std::fprintf(stderr, "[fbx_viewer] cannot open shaders in %s\n", shaderDir.c_str());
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
            std::fprintf(stderr, "[fbx_viewer] shader setup failed: %s\n", shaderError.c_str());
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

    // Camera framing: same fitViewDistance box-fit as fvm_viewer (vertex
    // bounds above, 0.9 rad vertical fov), expressed with the shared helpers.
    viewer::vec3 center{0.0f, 0.0f, 0.0f};
    float radius = 0.0f;
    float minDistance = 0.001f;
    viewer::OrbitCamera camera;
    auto refitCamera = [&]() {
        if (commands.empty()) return;
    center = {
        (boundsMin[0] + boundsMax[0]) * 0.5f,
        (boundsMin[1] + boundsMax[1]) * 0.5f,
        (boundsMin[2] + boundsMax[2]) * 0.5f
    };
    radius = 0.5f * std::sqrt(
        (boundsMax[0] - boundsMin[0]) * (boundsMax[0] - boundsMin[0]) +
        (boundsMax[1] - boundsMin[1]) * (boundsMax[1] - boundsMin[1]) +
        (boundsMax[2] - boundsMin[2]) * (boundsMax[2] - boundsMin[2]));

    camera.focus = center;
    camera.pivot = center;
    camera.yaw = 0.0f;
    camera.pitch = 0.35f;
    camera.distance = std::max(
        viewer::fitViewDistance(boundsMin, boundsMax,
                                static_cast<float>(width), static_cast<float>(height),
                                0.9f, camera.pitch) * orbitDistanceScale,
        1.0f);
    minDistance = std::max(radius * 0.01f, 0.001f);
    };
    refitCamera();
    bool dragging = false;
    bool dragMoved = false;
    unsigned dragButtonMask = 0;
    float lastX = 0.0f, lastY = 0.0f;
    bool done = false;
    bool openRequested = false;

    osgViewer::GraphicsWindow* window =
        dynamic_cast<osgViewer::GraphicsWindow*>(gc.get());
    osgGA::EventQueue* events = window ? window->getEventQueue() : nullptr;

    HWND hwnd = nullptr;
    IMGUI_CHECKVERSION();
    if (uiMode)
    {
        if (auto* win32 = dynamic_cast<osgViewer::GraphicsWindowWin32*>(gc.get()))
            hwnd = win32->getHWND();
        if (hwnd)
        {
            ImGui::CreateContext();
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            ImGui_ImplWin32_Init(hwnd);
            ImGui_ImplOpenGL3_Init("#version 460");
            g_prevWndProcFbxViewer = reinterpret_cast<WNDPROC>(
                SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(fbxViewerWndProc)));
        }
        else
        {
            std::fprintf(stderr, "[fbx_viewer] --ui needs a Win32 window; disabled\n");
            uiMode = false;
        }
    }

    auto processEvents = [&]() {
        // Pump the Win32 queue explicitly (same reason as fvm_viewer): this
        // loop never enters a blocking message pump, so without it queued
        // key/mouse messages are only dispatched opportunistically by the
        // driver - posted keys (and synthetic input) may never arrive.
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT) done = true;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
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
                dragButtonMask = ev->getButtonMask();
                lastX = ev->getX(); lastY = ev->getY();
                // Shared operator with fvm_viewer: LMB press sets the orbit
                // centre. The baseline has no GPU picking, so the centre is
                // the cursor ray's point on the focus plane (same math
                // OrbitCamera::zoomAt uses); the view itself does not move.
                if (dragButtonMask & osgGA::GUIEventAdapter::LEFT_MOUSE_BUTTON)
                {
                    float ndcX = 0.0f, ndcY = 0.0f;
                    viewer::cursorNdc(static_cast<int>(ev->getX()), static_cast<int>(ev->getY()),
                                      width, height, &ndcX, &ndcY);
                    const viewer::vec3 fwd = camera.forward();
                    const float tanV = std::tan(0.45f);
                    const viewer::vec3 dir = glm::normalize(
                        fwd + camera.right() * (ndcX * tanV * (static_cast<float>(width) / height)) +
                        camera.up() * (ndcY * tanV));
                    const float denom = glm::dot(dir, fwd);
                    if (denom > 1e-4f)
                        camera.setPivot(camera.eye() + dir * (camera.distance / denom));
                }
                break;
            case osgGA::GUIEventAdapter::DRAG:
                if (dragging)
                {
                    const float dx = ev->getX() - lastX;
                    const float dy = ev->getY() - lastY;
                    if (std::fabs(dx) + std::fabs(dy) > 1.0f) dragMoved = true;
                    // MMB pans (scene follows cursor), LMB orbits - same
                    // convention as fvm_viewer.
                    if (dragButtonMask & osgGA::GUIEventAdapter::MIDDLE_MOUSE_BUTTON)
                        camera.pan(dx, dy, static_cast<float>(height), 0.9f);
                    else
                        camera.orbit(dx, dy);
                    lastX = ev->getX(); lastY = ev->getY();
                }
                break;
            case osgGA::GUIEventAdapter::RELEASE:
                dragging = false;
                dragButtonMask = 0;
                (void)dragMoved;
                break;
            case osgGA::GUIEventAdapter::SCROLL:
            {
                // Cursor-anchored zoom, same convention as fvm_viewer:
                // wheel up = zoom in toward the cursor point, down = out.
                const float factor =
                    ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_UP ? 0.88f :
                    ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_DOWN ? 1.14f : 0.0f;
                if (factor > 0.0f)
                {
                    float ndcX = 0.0f, ndcY = 0.0f;
                    viewer::cursorNdc(static_cast<int>(ev->getX()), static_cast<int>(ev->getY()),
                                      width, height, &ndcX, &ndcY);
                    camera.zoomAt(factor, ndcX, ndcY,
                                  static_cast<float>(width) / height, 0.9f);
                }
                camera.distance = std::max(camera.distance, minDistance);
                break;
            }
            case osgGA::GUIEventAdapter::KEYDOWN:
                if (ev->getKey() == osgGA::GUIEventAdapter::KEY_Escape) done = true;
                else if (ev->getKey() == osgGA::GUIEventAdapter::KEY_O ||
                         ev->getUnmodifiedKey() == osgGA::GUIEventAdapter::KEY_O) openRequested = true;
                break;
            default:
                break;
            }
        }
    };

    std::printf("[fbx_viewer] baked: instances=%zu drawCommands=%zu vertices=%zu "
                "vbo=%.1f MB commands=%.1f MB gl-buffer=%.1f MB\n",
                commands.size(), commands.size(), bakedVertices,
                static_cast<double>(vboBytes) / (1024.0 * 1024.0),
                static_cast<double>(cmdBytes) / (1024.0 * 1024.0),
                static_cast<double>(glBufferBytes) / (1024.0 * 1024.0));
    std::printf("[fbx_viewer] load: parse=%.1f ms bake=%.1f ms upload=%.1f ms total=%.1f ms\n",
                parseMs, bakeMs, uploadMs, parseMs + bakeMs + uploadMs);
    if (beforeUpload.available && beforeUpload.usedMb >= 0.0)
        std::printf("[fbx_viewer] vram: %s before=%.1f/%.1f MB after=%.1f/%.1f MB "
                    "(used/free, delta=%.1f MB)\n",
                    beforeUpload.backend.c_str(),
                    beforeUpload.usedMb, beforeUpload.freeMb,
                    afterUpload.usedMb, afterUpload.freeMb,
                    afterUpload.usedMb - beforeUpload.usedMb);
    else if (beforeUpload.available)
        // ATI_meminfo reports only a free value; report the free-space drop.
        std::printf("[fbx_viewer] vram: %s free before=%.1f MB after=%.1f MB "
                    "(drop=%.1f MB; no used/total on this backend)\n",
                    beforeUpload.backend.c_str(),
                    beforeUpload.freeMb, afterUpload.freeMb,
                    beforeUpload.freeMb - afterUpload.freeMb);
    else
        std::printf("[fbx_viewer] vram: unavailable (shared-memory iGPU); "
                    "gl-buffer bytes are the memory metric\n");

    auto benchStart = std::chrono::high_resolution_clock::now();
    std::vector<double> frameTimes;
    size_t frameIndex = 0;
    size_t totalFrames = 0;
    double hudAccum = 0.0;
    double drawAccum = 0.0;
    double totalDrawMs = 0.0;

    auto reloadFrom = [&](const std::string& picked) {
        // Loading indicator: present one UI frame with the file name before
        // the synchronous parse/bake, so a multi-second load on a large FBX
        // does not look hung. (Initial CLI load happens before the window
        // exists and relies on the console timings instead.)
        if (uiMode && ImGui::GetCurrentContext())
        {
            gc->makeCurrent();
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_Always);
            ImGui::Begin("fbx_viewer", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
            ImGui::Text("Loading %s ...", picked.c_str());
            ImGui::End();
            ImGui::Render();
            ::glDisable(GL_DEPTH_TEST);
            ::glDepthMask(GL_FALSE);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            ::glEnable(GL_DEPTH_TEST);
            ::glDepthMask(GL_TRUE);
            gc->swapBuffers();
        }
        if (!loadAndBake(picked)) return;
        uploadBaked();
        ::glFinish();
        refitCamera();
        modelPath = picked;
        frameTimes.clear();
        benchStart = std::chrono::high_resolution_clock::now();
        frameIndex = 0;
        totalFrames = 0;
        hudAccum = 0.0;
        drawAccum = 0.0;
        totalDrawMs = 0.0;
        std::printf("[fbx_viewer] reloaded: instances=%zu drawCommands=%zu vertices=%zu\n",
                    commands.size(), commands.size(), bakedVertices);
    };

    while (!done)
    {
        const auto frameStart = std::chrono::high_resolution_clock::now();
        processEvents();
        if (openRequested)
        {
            openRequested = false;
            dragging = false;
            std::string picked;
            if (pickFbxFile(picked)) reloadFrom(picked);
        }
        gc->makeCurrent();

        const viewer::vec3 eyePos = camera.eye();
        const viewer::mat4 viewM = viewer::lookAtRH(
            eyePos, camera.focus, viewer::vec3(0.0f, 0.0f, 1.0f));
        const viewer::mat4 projM = viewer::perspectiveZO(
            0.9f, static_cast<float>(width) / height, 0.1f,
            std::max(radius * 20.0f, 100.0f));
        float viewProj[16];
        viewer::flatten(projM * viewM, viewProj);

        ::glViewport(0, 0, width, height);
        ::glClearColor(0.055f, 0.065f, 0.085f, 1.0f);
        ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        const auto drawStart = std::chrono::high_resolution_clock::now();
        g->glUseProgram(program);
        g->glUniformMatrix4fv(g->glGetUniformLocation(program, "uViewProj"),
                              1, GL_FALSE, viewProj);
        g->glUniform3f(g->glGetUniformLocation(program, "uCameraPos"),
                       eyePos.x, eyePos.y, eyePos.z);
        g->glUniform1ui(g->glGetUniformLocation(program, "uSelectedId"), 0xffffffffu);
        // PBR uniforms the shared fragment shader needs (same defaults as
        // fvm_viewer): without uLightDir the shader normalizes a zero vector
        // and the whole frame goes NaN-black.
        g->glUniform3f(g->glGetUniformLocation(program, "uLightDir"), 0.45f, 0.8f, 0.35f);
        g->glUniform1f(g->glGetUniformLocation(program, "uLightIntensity"), 2.6f);
        g->glUniform1f(g->glGetUniformLocation(program, "uRoughness"), 0.45f);
        g->glUniform1f(g->glGetUniformLocation(program, "uMetalness"), 0.05f);
        g->glBindVertexArray(vao);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, cmdBuf);
        // The whole baseline is a single multi-draw; static commands, no
        // culling, no per-frame GPU work before it. Authored transparency
        // blends unsorted with depth writes kept on (baseline approximation).
        if (hasTransparency)
        {
            ::glEnable(GL_BLEND);
            ::glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        }
        g->glMultiDrawArraysIndirect(GL_TRIANGLES, nullptr,
                                     static_cast<GLsizei>(commands.size()), 16);
        if (hasTransparency) ::glDisable(GL_BLEND);
        g->glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
        g->glBindVertexArray(0);
        g->glUseProgram(0);
        if (uiMode && ImGui::GetCurrentContext())
        {
            ImGui_ImplOpenGL3_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
            ImGui::Begin("fbx_viewer", nullptr, ImGuiWindowFlags_AlwaysAutoResize);
            ImGui::Text("%s", modelPath.empty() ? "(no model loaded)" : modelPath.c_str());
            if (ImGui::Button("Open FBX...")) openRequested = true;
            ImGui::Text("instances=%zu vertices=%zu", commands.size(), bakedVertices);
            ImGui::Text("drag orbit, wheel zoom, O open, ESC quit");
            ImGui::End();
            ImGui::Render();
            ::glDisable(GL_DEPTH_TEST);
            ::glDepthMask(GL_FALSE);
            ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
            ::glEnable(GL_DEPTH_TEST);
            ::glDepthMask(GL_TRUE);
        }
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
        std::printf("[fbx_viewer] frames=%zu average=%.3f ms (%.1f fps) "
                    "p50=%.3f p95=%.3f p99=%.3f stddev=%.3f\n",
                    frameTimes.size(), mean, 1000.0 / mean,
                    intervals[intervals.size() / 2],
                    intervals[static_cast<size_t>(intervals.size() * 0.95)],
                    intervals[static_cast<size_t>(intervals.size() * 0.99)],
                    std::sqrt(var / intervals.size()));
        std::printf("[fbx_viewer] draw=%.3f ms drawCalls=%zu\n",
                    totalFrames ? totalDrawMs / static_cast<double>(totalFrames) : 0.0,
                    commands.size());
    }

    if (uiMode && ImGui::GetCurrentContext())
    {
        ImGui_ImplOpenGL3_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        if (g_prevWndProcFbxViewer && hwnd)
            SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_prevWndProcFbxViewer));
    }
    g->glDeleteProgram(program);
    g->glDeleteShader(vert);
    g->glDeleteShader(frag);
    g->glDeleteBuffers(1, &vbo);
    g->glDeleteBuffers(1, &cmdBuf);
    if (selectionBuf) g->glDeleteBuffers(1, &selectionBuf);
    g->glDeleteVertexArrays(1, &vao);
    return 0;
}
