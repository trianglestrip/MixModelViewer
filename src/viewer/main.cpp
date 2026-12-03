// fvm_viewer - standalone OSG GL 4.6 host for the GPU-driven FVM renderer.
//
// The viewer owns its frame loop so that clear / cull / draw / swap ordering is
// explicit. OSG is used for context creation, window events and GLExtensions.
//
// Usage:
//   fvm_viewer <model.fvm> [--benchmark <seconds>] [--all-tiles] [--no-frustum]
//             [--pick-test] [--pick-xy <x> <y>] [--validate]
//             [--orbit-distance-scale <f>]
//
// Controls:
//   LMB drag   orbit        wheel      zoom
//   LMB click  pick + print properties
//   H          hide selected instance
//   R          restore all instances
//   P          print selected instance properties
//   ESC        quit

#include "fvm_format.h"
#include "pipeline.h"

#include <osg/GraphicsContext>
#include <osg/Timer>
#include <osgGA/EventQueue>
#include <osgGA/GUIEventAdapter>
#include <osgViewer/GraphicsWindow>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <string>
#include <string_view>
#include <vector>

namespace {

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

void buildFrustum(const float m[16], float out[24])
{
    const float* p = m;
    const float planes[6][4] = {
        {p[3] + p[0], p[7] + p[4], p[11] + p[8], p[15] + p[12]},
        {p[3] - p[0], p[7] - p[4], p[11] - p[8], p[15] - p[12]},
        {p[3] + p[1], p[7] + p[5], p[11] + p[9], p[15] + p[13]},
        {p[3] - p[1], p[7] - p[5], p[11] - p[9], p[15] - p[13]},
        {p[3] + p[2], p[7] + p[6], p[11] + p[10], p[15] + p[14]},
        {p[3] - p[2], p[7] - p[6], p[11] - p[10], p[15] - p[14]}
    };
    for (int f = 0; f < 6; ++f)
    {
        const float len = std::sqrt(planes[f][0] * planes[f][0] +
                                    planes[f][1] * planes[f][1] +
                                    planes[f][2] * planes[f][2]) + 1e-8f;
        for (int c = 0; c < 4; ++c) out[f * 4 + c] = planes[f][c] / len;
    }
}

void printProperties(const gpu::PropertyQuery& properties, uint32_t id)
{
    if (!properties.has(id))
    {
        std::printf("[pick] no property record for instance %u\n", id);
        return;
    }
    const std::string_view name = properties.name(id);
    std::printf("[pick] instance %u: %.*s\n", id,
                static_cast<int>(name.size()), name.data());
    const size_t count = properties.valueCount(id);
    for (size_t i = 0; i < count; ++i)
    {
        const fvm::PropertyStore::Value v = properties.value(id, i);
        std::printf("       %.*s = %.*s\n",
                    static_cast<int>(v.key.size()), v.key.data(),
                    static_cast<int>(v.value.size()), v.value.data());
    }
}

// CPU mirror of the GPU tile pass, for reporting only: the plane-vs-AABB
// test is deterministic, so the returned count equals the number of tiles the
// tile-cull dispatch marks visible for the same frustum.
uint32_t countVisibleTiles(const fvm::Model& model, const float frustum[24])
{
    const fvm::TileRecord* tiles = model.tileData();
    if (!tiles) return 0;
    uint32_t visible = 0;
    for (size_t t = 0; t < model.tileCount(); ++t)
    {
        bool inside = true;
        for (int f = 0; f < 6 && inside; ++f)
        {
            const float* plane = frustum + f * 4;
            const float px = plane[0] >= 0.0f ? tiles[t].maxAabb[0] : tiles[t].minAabb[0];
            const float py = plane[1] >= 0.0f ? tiles[t].maxAabb[1] : tiles[t].minAabb[1];
            const float pz = plane[2] >= 0.0f ? tiles[t].maxAabb[2] : tiles[t].minAabb[2];
            if (plane[0] * px + plane[1] * py + plane[2] * pz + plane[3] < 0.0f)
                inside = false;
        }
        if (inside) ++visible;
    }
    return visible;
}

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr,
            "Usage: fvm_viewer <model.fvm> [--benchmark <seconds>] "
            "[--all-tiles] [--no-frustum] [--pick-test] [--validate] "
            "[--orbit-distance-scale <f>]\n");
        return 1;
    }

    const std::string modelPath = argv[1];
    const int width = 1280, height = 720;
    double benchmarkSeconds = 0.0;
    bool allTiles = false;
    bool noFrustum = false;
    bool pickTest = false;
    bool validate = false;
    float orbitDistanceScale = 1.0f;
    int pickX = width / 2, pickY = height / 2;
    for (int i = 2; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--benchmark" && i + 1 < argc) benchmarkSeconds = std::atof(argv[++i]);
        else if (arg == "--all-tiles") allTiles = true;
        else if (arg == "--no-frustum") noFrustum = true;
        else if (arg == "--pick-test") pickTest = true;
        else if (arg == "--validate") validate = true;
        else if (arg == "--orbit-distance-scale" && i + 1 < argc)
            orbitDistanceScale = static_cast<float>(std::atof(argv[++i]));
        else if (arg == "--pick-xy" && i + 2 < argc)
        {
            pickX = std::atoi(argv[++i]);
            pickY = std::atoi(argv[++i]);
        }
    }

    // Memory-mapped load: the model stays in the page cache and the GPU
    // buffers are filled straight from the mapped bytes.
    const auto tLoad0 = std::chrono::high_resolution_clock::now();
    fvm::Model model;
    std::string errorText;
    if (!model.open(modelPath, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] load failed: %s\n", errorText.c_str());
        return 2;
    }
    const double loadMs = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - tLoad0).count();
    std::printf("[fvm_viewer] mmap loaded: geometries=%zu instances=%zu properties=%zu "
                "file=%.1f MB in %.1f ms\n",
                model.geometryCount(), model.instanceCount(), model.propertyCount(),
                model.fileSize() / (1024.0 * 1024.0), loadMs);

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
        std::fprintf(stderr, "[fvm_viewer] failed to create OpenGL 4.6 context\n");
        return 3;
    }
    gc->realize();
    gc->makeCurrent();
    if (!gc->getState()) return 4;
    osg::RenderInfo ri(gc->getState(), nullptr);
    osg::GLExtensions* g = gpu::gl(ri);
    if (!g || !g->glMultiDrawElementsIndirect || !g->glDispatchCompute)
    {
        std::fprintf(stderr, "[fvm_viewer] GL 4.6 entry points unavailable\n");
        return 4;
    }
    std::printf("[fvm_viewer] GL: %s\n",
                reinterpret_cast<const char*>(::glGetString(GL_VERSION)));

    ::glEnable(GL_DEPTH_TEST);
    ::glDepthFunc(GL_LESS);
    // Culling disabled until winding order is verified for generated FBX.
    ::glDisable(GL_CULL_FACE);

    gpu::Pipeline pipeline(model);
    if (!pipeline.initialize(g, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pipeline init failed: %s\n",
                     errorText.empty() ? "(no message)" : errorText.c_str());
        return 5;
    }

    gpu::PickTarget pickTarget;
    if (!pickTarget.initialize(g, width, height, &errorText))
    {
        std::fprintf(stderr, "[fvm_viewer] pick target failed: %s\n", errorText.c_str());
        return 6;
    }

    pipeline.setFrustumCulling(!noFrustum);
    gpu::ProgressiveScheduler scheduler(model, allTiles ? model.instanceCount() + 1 : 4096);
    gpu::PropertyQuery properties(model);

    const Vec3 center = {
        (model.header().min[0] + model.header().max[0]) * 0.5f,
        (model.header().min[1] + model.header().max[1]) * 0.5f,
        (model.header().min[2] + model.header().max[2]) * 0.5f
    };
    const float radius = 0.5f * std::sqrt(
        (model.header().max[0] - model.header().min[0]) * (model.header().max[0] - model.header().min[0]) +
        (model.header().max[1] - model.header().min[1]) * (model.header().max[1] - model.header().min[1]) +
        (model.header().max[2] - model.header().min[2]) * (model.header().max[2] - model.header().min[2]));

    float orbitYaw = 0.0f;
    float orbitPitch = 0.35f;
    // The scale flag zooms the camera in for tile-culling benchmarks: a
    // fraction of the default framing distance leaves most tiles outside the
    // frustum, which is the workload the hierarchical cull is built for.
    float orbitDistance = std::max(radius * 2.5f * orbitDistanceScale, 1.0f);
    Vec3 focus = center;
    uint32_t selectedId = 0xffffffffu;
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
                if (dragging && !dragMoved)
                {
                    const int px = static_cast<int>(ev->getX());
                    const int py = static_cast<int>(ev->getY());
                    float pickView[16], pickProj[16], pickVP[16], pickFrustum[24];
                    const Vec3 eye = {
                        focus.x + orbitDistance * std::cos(orbitPitch) * std::sin(orbitYaw),
                        focus.y + orbitDistance * std::cos(orbitPitch) * std::cos(orbitYaw),
                        focus.z + orbitDistance * std::sin(orbitPitch)
                    };
                    lookAt(eye, focus, {0, 0, 1}, pickView);
                    perspective(0.9f, static_cast<float>(width) / height, 0.1f,
                                std::max(radius * 20.0f, 100.0f), pickProj);
                    multiply(pickProj, pickView, pickVP);
                    buildFrustum(pickVP, pickFrustum);
                    pipeline.renderPick(g, pickVP, pickFrustum, &eye.x,
                                        scheduler.update(0), &pickTarget, px, py);
                    const uint32_t encoded = pickTarget.read(g);
                    if (encoded != 0)
                    {
                        selectedId = encoded - 1u;
                        std::printf("[pick] x=%d y=%d -> instance %u\n", px, py, selectedId);
                        printProperties(properties, selectedId);
                    }
                    else
                    {
                        std::printf("[pick] x=%d y=%d -> miss\n", px, py);
                    }
                }
                dragging = false;
                break;
            case osgGA::GUIEventAdapter::SCROLL:
                if (ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_UP)
                    orbitDistance *= 0.88f;
                else if (ev->getScrollingMotion() == osgGA::GUIEventAdapter::SCROLL_DOWN)
                    orbitDistance *= 1.14f;
                orbitDistance = std::max(orbitDistance, radius * 0.01f);
                break;
            case osgGA::GUIEventAdapter::KEYDOWN:
                switch (ev->getKey())
                {
                case 'h': case 'H':
                    if (selectedId != 0xffffffffu)
                    {
                        pipeline.setVisible(selectedId, false, g);
                        std::printf("[input] hid instance %u\n", selectedId);
                    }
                    break;
                case 'r': case 'R':
                    for (uint32_t i = 0; i < model.instanceCount(); ++i)
                        pipeline.setVisible(i, true, g);
                    std::printf("[input] restored %zu instances\n", model.instanceCount());
                    break;
                case 'p': case 'P':
                    if (selectedId != 0xffffffffu) printProperties(properties, selectedId);
                    break;
                case osgGA::GUIEventAdapter::KEY_Escape:
                    done = true;
                    break;
                default:
                    break;
                }
                break;
            default:
                break;
            }
        }
    };

    const auto benchStart = std::chrono::high_resolution_clock::now();
    std::vector<double> frameTimes;
    size_t frameIndex = 0;
    uint32_t lastFrameVisible = 0;
    double hudAccum = 0.0;
    // Hoisted out of the frame loop so the validation pass can replay the
    // last camera setup.
    float view[16], proj[16], viewProj[16], frustum[24];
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
        buildFrustum(viewProj, frustum);
        const std::vector<uint8_t>& activation = scheduler.update(0);

        ::glViewport(0, 0, width, height);
        ::glClearColor(0.055f, 0.065f, 0.085f, 1.0f);
        ::glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        pipeline.render(g, viewProj, frustum, &eye.x, activation, selectedId);
        pipeline.pollGpuCullMs(g);
        pipeline.pollInstanceCullMs(g);
        gc->swapBuffers();

        const double frameMs = std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - frameStart).count();
        hudAccum += frameMs;
        frameTimes.push_back(std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - benchStart).count());
        ++frameIndex;

        if (hudAccum > 1000.0)
        {
            // Non-blocking readback: the fence tells us which ring slot has
            // already finished on the GPU, so the HUD never stalls the loop.
            uint64_t visible = 0;
            if (pipeline.pollVisibleCount(g, &visible))
                lastFrameVisible = static_cast<uint32_t>(visible);
            std::printf("[hud] fps=%.1f cull=%.3fms draw=%.3fms active=%zu/%zu visible=%u selected=%s\n",
                        1000.0 / (hudAccum / static_cast<double>(frameIndex)),
                        pipeline.stats().cullMs, pipeline.stats().drawMs,
                        scheduler.activeInstanceCount(), model.instanceCount(),
                        lastFrameVisible,
                        selectedId == 0xffffffffu ? "-" : std::to_string(selectedId).c_str());
            hudAccum = 0.0;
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
        std::printf("[fvm_viewer] frames=%zu average=%.3f ms (%.1f fps) "
                    "p50=%.3f p95=%.3f p99=%.3f stddev=%.3f\n",
                    frameTimes.size(), mean, 1000.0 / mean,
                    intervals[intervals.size() / 2],
                    intervals[static_cast<size_t>(intervals.size() * 0.95)],
                    intervals[static_cast<size_t>(intervals.size() * 0.99)],
                    std::sqrt(var / intervals.size()));
        std::printf("[fvm_viewer] cull=%.3f ms draw=%.3f ms drawCalls=%u gpu-cull=%.3f ms "
                    "gpu-cull-p2=%.3f ms (n=%u/%u)\n",
                    pipeline.stats().cullMs, pipeline.stats().drawMs,
                    pipeline.stats().drawCalls,
                    pipeline.stats().avgGpuCullMs(),
                    pipeline.stats().avgGpuInstanceCullMs(),
                    pipeline.stats().gpuCullSamples,
                    pipeline.stats().gpuInstanceCullSamples);
        std::printf("[fvm_viewer] active instances=%zu/%zu tiles=%zu visible(last)=%u\n",
                    scheduler.activeInstanceCount(), model.instanceCount(),
                    scheduler.update(0).size(),
                    static_cast<uint32_t>(pipeline.readVisibleCount(g)));
        std::printf("[fvm_viewer] gl-buffer=%.1f MB (VBO/EBO compressed + SSBOs + commands)\n",
                    static_cast<double>(pipeline.buffers().glBufferBytes) / (1024.0 * 1024.0));
        const gpu::GpuMemoryInfo vram = gpu::probeGpuMemory(g);
        if (vram.available && vram.usedMb >= 0.0)
            std::printf("[fvm_viewer] vram: %s used=%.1f MB free=%.1f MB\n",
                        vram.backend.c_str(), vram.usedMb, vram.freeMb);
        else if (vram.available)
            std::printf("[fvm_viewer] vram: %s free=%.1f MB (no used/total on this backend)\n",
                        vram.backend.c_str(), vram.freeMb);
        else
            std::printf("[fvm_viewer] vram: unavailable (shared-memory iGPU); "
                        "gl-buffer bytes are the memory metric\n");
        if (model.tileCount() > 0)
            std::printf("[fvm_viewer] tiles visible (last frustum)=%u/%zu\n",
                        countVisibleTiles(model, frustum), model.tileCount());
    }

    if (pickTest)
    {
        // The camera is the one the last frame used, so the same matrices
        // apply and only the cursor pixel has to be resolved.
        float pickView[16], pickProj[16], pickVP[16], pickFrustum[24];
        lookAt(eye, focus, {0, 0, 1}, pickView);
        perspective(0.9f, static_cast<float>(width) / height, 0.1f,
                    std::max(radius * 20.0f, 100.0f), pickProj);
        multiply(pickProj, pickView, pickVP);
        buildFrustum(pickVP, pickFrustum);
        pipeline.renderPick(g, pickVP, pickFrustum, &eye.x, scheduler.update(0),
                            &pickTarget, pickX, pickY);
        const uint32_t encoded = pickTarget.read(g);
        std::printf("[pick-test] x=%d y=%d encoded=%u instance=%u\n",
                    pickX, pickY, encoded, encoded ? encoded - 1u : 0xffffffffu);
        if (encoded) printProperties(properties, encoded - 1u);
    }

    if (validate)
    {
        // Consistency gate for the cull outputs. The per-frame reset must
        // clear the previous instance count of every geometry, otherwise the
        // indirect draw reads past the end of the compact list.
        uint64_t visibleTotal = 0;
        uint64_t submittedTotal = 0;
        std::string validationError;
        const bool ok = pipeline.validateVisibleCounts(g, &validationError,
                                                       &visibleTotal, &submittedTotal);
        std::printf("[validate] cull-outputs %s visible=%llu submitted=%llu geometries=%zu\n",
                    ok ? "PASS" : "FAIL",
                    static_cast<unsigned long long>(visibleTotal),
                    static_cast<unsigned long long>(submittedTotal),
                    model.geometryCount());
        if (!ok) std::printf("[validate] %s\n", validationError.c_str());

        // Hide one instance and check that the visible count drops by one.
        // A stale instance count would keep the old value and the draw would
        // still submit the hidden instance.
        if (ok && model.instanceCount() > 0)
        {
            const uint32_t victim = static_cast<uint32_t>(model.instanceCount() / 2);
            pipeline.setVisible(victim, false, g);
            pipeline.render(g, viewProj, frustum, &eye.x, scheduler.update(0), selectedId);
            uint64_t afterHide = 0;
            uint64_t afterHideSubmitted = 0;
            const bool hideOk = pipeline.validateVisibleCounts(g, &validationError,
                                                               &afterHide, &afterHideSubmitted);
            const bool dropped = hideOk && afterHide + 1 == visibleTotal;
            std::printf("[validate] hide-instance %s visible=%llu submitted=%llu (expected %llu)\n",
                        dropped ? "PASS" : "FAIL",
                        static_cast<unsigned long long>(afterHide),
                        static_cast<unsigned long long>(afterHideSubmitted),
                        static_cast<unsigned long long>(visibleTotal - 1));
            if (!dropped)
                std::printf("[validate] hiding instance %u did not change the visible count: %s\n",
                            victim, validationError.c_str());
            pipeline.setVisible(victim, true, g);
        }
    }

    pickTarget.destroy(g);
    pipeline.release(g);
    return 0;
}
