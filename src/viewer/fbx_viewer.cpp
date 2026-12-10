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
#include "fbx_bake.h"
#include "imgui_host.h"
#include "ufbx_mesh_util.h"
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
#include <string>
#include <vector>

#include "frame_stats.h"

namespace {

extern "C" {
    // Same discrete-GPU preference exports as fvm_viewer: without them this
    // exe lands on the integrated GPU, whose SSBO binding limit (16) rejects
    // instance.frag's bindings 15/16 at compile time.
    __declspec(dllexport) DWORD NvOptimusEnablement = 0x00000001;
    __declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 0x00000001;
}

// 16 bytes, the stride glMultiDrawArraysIndirect(GL_TRIANGLES, ...) expects
// from the bound GL_DRAW_INDIRECT_BUFFER: the command struct and the bake
// output live in fbx_bake.h.

// Mesh reading (positions/normals, triangulation) and material sampling come
// from core/ufbx_mesh_util.h - the same helpers the converter uses, including
// the corner-space index convention that keeps faces from scrambling.

} // namespace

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

    viewer::BakedScene baked;
    std::vector<float>& interleaved = baked.interleaved;
    std::vector<DrawArraysIndirectCommand>& commands = baked.commands;
    float (&boundsMin)[3] = baked.boundsMin;
    float (&boundsMax)[3] = baked.boundsMax;
    size_t& bakedVertices = baked.vertices;
    bool& hasTransparency = baked.hasTransparency;
    double& parseMs = baked.parseMs;
    double& bakeMs = baked.bakeMs;
    if (!modelPath.empty() && !viewer::bakeFbx(modelPath, requestedInstances, &baked, nullptr)) return 2;

    // ---------------------------------------------------------------------------
    // Phase 3: GL context + upload.
    // ---------------------------------------------------------------------------
    // GL 4.6 core context; the field set is shared with fvm_viewer.
    auto traits = viewer::makeViewerTraits(width, height, false);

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
    // shader directory is baked next to the executable by the build;
    // gpu::loadShaderSource also falls back to the source tree.
    std::string shaderError;
    unsigned int vert = 0, frag = 0, program = 0;
    {
        std::string vertSrc, fragSrc;
        if (!gpu::loadShaderSource("direct.vert.glsl", &vertSrc, &shaderError) ||
            !gpu::loadShaderSource("instance.frag.glsl", &fragSrc, &shaderError))
        {
            std::fprintf(stderr, "[fbx_viewer] %s\n", shaderError.c_str());
            return 6;
        }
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
    if (uiMode)
    {
        if (auto* win32 = dynamic_cast<osgViewer::GraphicsWindowWin32*>(gc.get()))
            hwnd = win32->getHWND();
        std::string hostError;
        if (!viewer::initImGuiHost(hwnd, std::string(), 16.0f, &hostError))
        {
            std::fprintf(stderr, "[fbx_viewer] %s; UI disabled\n", hostError.c_str());
            uiMode = false;
        }
    }

    auto processEvents = [&]() {
        // Pump the Win32 queue explicitly (same reason as fvm_viewer): this
        // loop never enters a blocking message pump, so without it queued
        // key/mouse messages are only dispatched opportunistically by the
        // driver - posted keys (and synthetic input) may never arrive.
        if (viewer::pumpWin32Messages()) done = true;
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
            viewer::beginImGuiFrame();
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
        if (!viewer::bakeFbx(picked, requestedInstances, &baked, nullptr)) return;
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
            viewer::beginImGuiFrame();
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
        const viewer::FrameTimeSummary summary = viewer::summarizeFrameTimes(frameTimes);
        std::printf("[fbx_viewer] frames=%zu average=%.3f ms (%.1f fps) "
                    "p50=%.3f p95=%.3f p99=%.3f stddev=%.3f\n",
                    summary.frames, summary.meanMs, summary.fps,
                    summary.p50Ms, summary.p95Ms, summary.p99Ms, summary.stddevMs);
        std::printf("[fbx_viewer] draw=%.3f ms drawCalls=%zu\n",
                    totalFrames ? totalDrawMs / static_cast<double>(totalFrames) : 0.0,
                    commands.size());
    }

    if (uiMode && ImGui::GetCurrentContext())
    {
        viewer::shutdownImGuiHost();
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
