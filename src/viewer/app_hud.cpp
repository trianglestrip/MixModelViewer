#include "viewer_app.h"

#include "profile.h"
#include "imgui_host.h"

#include <imgui.h>
#include "backends/imgui_impl_opengl3.h"
#include "backends/imgui_impl_win32.h"

#include <cstdio>

namespace viewer {

namespace {

// One-shot LOD feasibility probe state: the probe is a diagnostic that only
// means something once per run.
bool g_lodProbeDone = false;

} // namespace

// LOD feasibility probe: what fraction of instances project below a few
// pixels at the current camera? A cube of edge 1 has a screen size of
// scale * focal / distance, focal = h / (2 tan(fov/2)). Prints once.
void ViewerApp::runLodProbe()
{
    if (!features.is(viewer::Feature::LodProbe) || g_lodProbeDone || !pipeline ||
        model.instanceCount() == 0)
        return;
    g_lodProbeDone = true;
    const fvm::Instance* insts = model.instanceData();
    const size_t n = model.instanceCount();
    const size_t stride = std::max<size_t>(1, n / 50000);
    const viewer::vec3 eye = camera.eye();
    const float focal = static_cast<float>(height) / (2.0f * std::tan(0.45f));
    size_t lt1 = 0, lt2 = 0, lt4 = 0, lt8 = 0, total = 0;
    for (size_t i = 0; i < n; i += stride)
    {
        const fvm::Instance& in = insts[i];
        const float dx = in.t[0] - eye.x;
        const float dy = in.t[1] - eye.y;
        const float dz = in.t[2] - eye.z;
        const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
        const float px = d > 1e-3f ? in.scale * focal / d : 1.0f;
        ++total;
        if (px < 1.0f) ++lt1;
        if (px < 2.0f) ++lt2;
        if (px < 4.0f) ++lt4;
        if (px < 8.0f) ++lt8;
    }
    std::printf("[lod] samples=%zu <1px=%.1f%% <2px=%.1f%% <4px=%.1f%% <8px=%.1f%%\n",
                total,
                total ? 100.0 * lt1 / total : 0.0,
                total ? 100.0 * lt2 / total : 0.0,
                total ? 100.0 * lt4 / total : 0.0,
                total ? 100.0 * lt8 / total : 0.0);
}

// UE-style statistics panel, top-right: frame timing, draw accounting,
// per-zone CPU costs, display controls and scheduler state.
void ViewerApp::drawStatisticsPanel()
{
    if (frameTimes.size() <= 2) return;
    std::vector<double> intervals;
    intervals.reserve(frameTimes.size() - 1);
    for (size_t i = 1; i < frameTimes.size(); ++i)
        intervals.push_back(frameTimes[i] - frameTimes[i - 1]);
    std::sort(intervals.begin(), intervals.end());
    const double p50 = intervals[intervals.size() / 2];
    const double fps = 1000.0 / p50;
    ImGui::SetNextWindowPos(ImVec2(static_cast<float>(width) - 360.0f, 10.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(350, 300), ImGuiCond_FirstUseEver);
    ImGui::Begin("Statistics", nullptr,
                 ImGuiWindowFlags_AlwaysAutoResize |
                 (hudPinned ? ImGuiWindowFlags_NoCollapse : 0));
    // Pinned HUD: never let a stray click collapse the panel.
    if (hudPinned && ImGui::IsWindowCollapsed())
        ImGui::SetWindowCollapsed(false);
    // Compact panel: two values per row; normal font size (the 80% scale
    // read as too small).
    ImGui::SetWindowFontScale(1.0f);
    ImGui::Text("FPS %5.1f   Frame %6.3f ms", fps, p50);
    if (pipeline && scheduler)
    {
        ImGui::Text("CPU %6.3f   Submit %5.3f ms",
                    pipeline->stats().cullMs + pipeline->stats().drawMs,
                    pipeline->stats().drawMs);
    }
    else
        ImGui::Text("No model loaded");
    ImGui::Separator();
    // Vertex/triangle accounting. "src" is the unique geometry
    // the file stores, "inst" unwraps every instance (the naive
    // cost), "drawn" is what the GPU submitted this frame after
    // tile/frustum culling and progressive activation.
    uint64_t drawnVertices = 0;
    uint64_t drawnTriangles = 0;
    if (pipeline && pipeline->hasVisibleCounts())
    {
        const std::vector<uint32_t>& counts = pipeline->lastVisibleCounts();
        const size_t n = std::min(counts.size(), modelStats.verticesPerGeometry.size());
        for (size_t g = 0; g < n; ++g)
        {
            drawnVertices += static_cast<uint64_t>(counts[g]) * modelStats.verticesPerGeometry[g];
            drawnTriangles += static_cast<uint64_t>(counts[g]) * modelStats.trianglesPerGeometry[g];
        }
    }
    const double drawnPct = modelStats.instancedVertices
                                ? 100.0 * static_cast<double>(drawnVertices) /
                                      static_cast<double>(modelStats.instancedVertices)
                                : 0.0;
    ImGui::Text("Vtx %s / %s  drawn %s (%.0f%%)",
                formatCount(modelStats.geomVertices).c_str(),
                formatCount(modelStats.instancedVertices).c_str(),
                formatCount(drawnVertices).c_str(), drawnPct);
    ImGui::Text("Tri %s / %s  drawn %s",
                formatCount(modelStats.geomTriangles).c_str(),
                formatCount(modelStats.instancedTriangles).c_str(),
                formatCount(drawnTriangles).c_str());
    ImGui::Text("Inst %u / %zu", lastFrameVisible, model.instanceCount());
    if (model.tileCount() > 0)
    {
        ImGui::SameLine(160.0f);
        ImGui::Text("Tiles %u / %zu",
                    countVisibleTiles(model, frustum), model.tileCount());
    }
    if (pipeline && scheduler)
    {
        ImGui::Text("Draws %u   Cull %5.3f ms", pipeline->stats().drawCalls,
                    pipeline->stats().avgGpuCullMs());
        ImGui::Text("Cull2 %5.3f   Draw %5.3f ms",
                    pipeline->stats().avgGpuInstanceCullMs(),
                    pipeline->stats().avgGpuDrawMs());
    }
    ImGui::Separator();
    // Live per-zone CPU costs of the previous frame on one wrapped line
    // (zone names are fixed string literals, safe to print). Saves vertical
    // space over one row per zone.
    {
        std::string zonesText;
        char item[64];
        for (const auto& zone : fvm::profile::lastFrameZones())
        {
            std::snprintf(item, sizeof(item), "%s %.2f  ", zone.first, zone.second);
            zonesText += item;
        }
        ImGui::TextWrapped("%s", zonesText.c_str());
    }
    ImGui::Separator();
    // Round-7 state: vertex colors, backface culling decision and
    // the progressive scheduler's activation progress.
    ImGui::Text("Colors %s   Backface %s", model.hasColors() ? "on" : "off",
                backfaceCulling ? "on" : "off");
    ImGui::Text("Alpha %s", features.is(viewer::Feature::AlphaBlend) ? "on" : "off (glass opaque)");
    if (features.is(viewer::Feature::Edges))
    {
        ImGui::SameLine(160.0f);
        ImGui::Text("Edges %s", model.hasEdges() ? "on" : "n/a");
    }
    if (features.is(viewer::Feature::Msaa))
    {
        ImGui::SameLine(160.0f);
        ImGui::Text("MSAA %dx", static_cast<int>(grantedSamples));
    }
    ImGui::Text("Selected %zu%s", selectionCount,
                isolateMode ? " (isolated)" : "");
    {
        static char nameFilter[128] = {};
        ImGui::SetNextItemWidth(140.0f);
        ImGui::InputText("##namefilter", nameFilter, sizeof(nameFilter));
        ImGui::SameLine();
        if (ImGui::Button("Select name")) selectByName(nameFilter, false);
        ImGui::SameLine();
        if (ImGui::Button("+##namesel")) selectByName(nameFilter, true);
    }
    drawHierarchyPanel();
    drawSceneGraphPanel();
    // Display mode (roadmap P1): shaded / wireframe / monochrome,
    // plus an independent feature-edge overlay checkbox.
    ImGui::Separator();
    int displayIndex = static_cast<int>(displayMode);
    bool displayChanged = false;
    displayChanged |= ImGui::RadioButton("Shaded", &displayIndex, 0);
    ImGui::SameLine();
    displayChanged |= ImGui::RadioButton("Wireframe", &displayIndex, 1);
    ImGui::SameLine();
    displayChanged |= ImGui::RadioButton("Mono", &displayIndex, 2);
    if (displayChanged)
    {
        displayMode = static_cast<gpu::DisplayMode>(displayIndex);
        bus.configChanged.emit(features);
    }
    // Post-processing: every optional image effect as a HUD toggle.
    // MSAA is requested on the OSG context at startup, so it is shown as a
    // read-only status (changing it at runtime would not take effect).
    ImGui::Separator();
    ImGui::TextDisabled("Post-processing");
    bool ssaoOn = features.is(viewer::Feature::Ssao);
    if (ImGui::Checkbox("SSAO", &ssaoOn))
    {
        features.set(viewer::Feature::Ssao, ssaoOn);
        bus.configChanged.emit(features);
    }
    if (ssaoOn)
    {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(110.0f);
        if (ImGui::SliderFloat("radius", &features.ssaoRadius, 0.05f, 3.0f, "%.2f"))
            bus.configChanged.emit(features);
    }
    bool taaOn = taaEnabled;
    if (ImGui::Checkbox("TAA", &taaOn))
    {
        taaEnabled = taaOn;
        if (taaOn) mrtEnabled = true; // TAA needs the normal+velocity MRT
        bus.configChanged.emit(features);
    }
    ImGui::SameLine();
    bool blendOn = features.is(viewer::Feature::AlphaBlend);
    if (ImGui::Checkbox("Alpha blend", &blendOn))
    {
        features.set(viewer::Feature::AlphaBlend, blendOn);
        bus.configChanged.emit(features);
    }
    bool edgesOn = features.is(viewer::Feature::Edges);
    if (ImGui::Checkbox("Feature edges", &edgesOn))
    {
        features.set(viewer::Feature::Edges, edgesOn);
        bus.configChanged.emit(features);
    }
    ImGui::SameLine();
    bool backfaceOn = features.is(viewer::Feature::BackfaceCulling);
    if (ImGui::Checkbox("Backface", &backfaceOn))
    {
        features.set(viewer::Feature::BackfaceCulling, backfaceOn);
        bus.configChanged.emit(features);
    }
    // Environment IBL selector: presets are built in; file paths come from
    // --env <file.hdr>. The sky toggle only controls the background pass.
    {
        static const char* kEnvItems[] = {"none", "studio", "sunset", "overcast", "night"};
        constexpr int kEnvCount = 5;
        int current = 0;
        for (int i = 0; i < kEnvCount; ++i)
            if (env == kEnvItems[i]) current = i;
        ImGui::SetNextItemWidth(150.0f);
        if (ImGui::BeginCombo("Environment", kEnvItems[current]))
        {
            for (int i = 0; i < kEnvCount; ++i)
            {
                const bool selected = (i == current);
                if (ImGui::Selectable(kEnvItems[i], selected))
                {
                    env = kEnvItems[i];
                    if (pipeline && g)
                    {
                        std::string envError;
                        if (!pipeline->setEnvironment(g, env, &envError))
                            std::fprintf(stderr, "[env] %s\n", envError.c_str());
                    }
                }
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Checkbox("Sky bg", &envBackground) && pipeline)
            pipeline->setEnvironmentBackground(envBackground);
    }
    ImGui::Text("MSAA %dx (restart to change)", grantedSamples);
    // Operator speed multipliers: pan/zoom are applied per input event,
    // move per frame while WASD/E/C are held.
    ImGui::SliderFloat("Pan speed", &panSpeed, 0.1f, 5.0f, "%.2f");
    ImGui::SliderFloat("Zoom speed", &zoomSpeed, 0.1f, 5.0f, "%.2f");
    ImGui::SliderFloat("Move speed (WASD/EC)", &moveSpeed, 0.1f, 5.0f, "%.2f");
    ImGui::Separator();
    ImGui::ColorEdit3("Background", &backgroundColor.x,
                      ImGuiColorEditFlags_NoInputs);
    ImGui::SliderFloat("Light intensity", &lightIntensity, 0.0f, 6.0f, "%.2f");
    ImGui::Checkbox("Fog", &fogEnabled);
    if (fogEnabled)
    {
        ImGui::SliderFloat("Fog start", &fogStart, 0.0f, 5000.0f, "%.1f");
        ImGui::SliderFloat("Fog end", &fogEnd, 1.0f, 10000.0f, "%.1f");
        ImGui::ColorEdit3("Fog color", fogColor, ImGuiColorEditFlags_NoInputs);
    }
    ImGui::Checkbox("Section plane", &clipEnabled);
    if (clipEnabled)
    {
        int axis = clipAxis;
        if (ImGui::RadioButton("X", axis == 0)) clipAxis = 0;
        ImGui::SameLine();
        if (ImGui::RadioButton("Y", axis == 1)) clipAxis = 1;
        ImGui::SameLine();
        if (ImGui::RadioButton("Z", axis == 2)) clipAxis = 2;
        ImGui::SliderFloat("Clip value", &clipValue, -10000.0f, 10000.0f, "%.2f");
        ImGui::Checkbox("Invert", &clipInvert);
    }
    ImGui::Text("PBR rough=%.2f metal=%.2f", pbrRoughness, pbrMetalness);
    if (scheduler)
        ImGui::Text("Sched %llu / %llu",
                    static_cast<unsigned long long>(scheduler->activeInstanceCount()),
                    static_cast<unsigned long long>(model.instanceCount()));
    if (scheduler && scheduler->activeCostCap() > 0)
        ImGui::Text("Cost %zu / %zu (total %zu)",
                    scheduler->activeCost(),
                    scheduler->activeCostCap(),
                    scheduler->totalCost());
    if (scheduler)
        ImGui::Text("Center %.3f  Cover %.3f  Sel %zu/%zu  Evicted %zu",
                    scheduler->centerCoverage(),
                    scheduler->coverageActive(),
                    scheduler->selectedTilesActive(),
                    scheduler->selectedTilesCount(),
                    scheduler->evictedTilesTotal());
    ImGui::Text("Budget %zu", budgetController.rawBudget());
    if (budgetController.targetFpsEnabled())
    {
        ImGui::SameLine(160.0f);
        ImGui::Text("Target %.0f fps", budgetController.targetFps());
        ImGui::Text("Deadzone %.1f-%.1f ms",
                    budgetController.growBelowMs(), budgetController.shrinkAboveMs());
    }
    if (features.is(viewer::Feature::LodProxyDegrade))
        ImGui::Text("LOD proxy %.1f px (interact)", features.lodProxyPx);
    ImGui::Separator();
    if (pipeline)
        ImGui::Text("GL %.1f MB", pipeline->memoryReport().glBufferBytes / (1024.0 * 1024.0));
    ImGui::SameLine(160.0f);
    ImGui::Text("RSS %.1f MB", processRssMb());
    ImGui::SetWindowFontScale(1.0f);
    ImGui::End();
}

// File loading panel, top-left: FVM list, FBX conversion queue and the
// conversion poll.
void ViewerApp::drawLoadPanel()
{
    ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(300, 380), ImGuiCond_FirstUseEver);
    ImGui::Begin("Load model", nullptr,
                 hudPinned ? ImGuiWindowFlags_NoCollapse : ImGuiWindowFlags_None);
    if (hudPinned && ImGui::IsWindowCollapsed())
        ImGui::SetWindowCollapsed(false);
    if (loadInProgress.load())
        ImGui::TextColored(ImVec4(1.0f, 0.85f, 0.3f, 1.0f), "正在加载 FVM...");
    if (convertJob.active)
    {
        ImGui::Text("转换中（fbx2fvm）...");
        if (WaitForSingleObject(convertJob.pi.hProcess, 0) == WAIT_OBJECT_0)
        {
            // A crashed/failed converter exits non-zero; without this
            // check a stale uigen_<name>.fvm from an earlier run would
            // be silently loaded as if it were the new conversion.
            DWORD exitCode = 0;
            GetExitCodeProcess(convertJob.pi.hProcess, &exitCode);
            CloseHandle(convertJob.pi.hProcess);
            CloseHandle(convertJob.pi.hThread);
            convertJob.active = false;
            if (exitCode != 0)
            {
                std::printf("[hud] conversion failed (exit %lu): %s\n",
                            static_cast<unsigned long>(exitCode),
                            convertJob.outputPath.c_str());
            }
            else
            {
                // Completion handling lives in the connected slot; the
                // poll block only closes handles and reports the event.
                conversionFinished.emit();
            }
        }
    }
    if (ImGui::CollapsingHeader("FVM (直接加载)", ImGuiTreeNodeFlags_DefaultOpen))
    {
        if (fvmFiles.empty())
            ImGui::TextDisabled("(none) - convert an FBX below, or drop a .fvm next to this exe");
        for (const ModelEntry& e : fvmFiles)
        {
            if (ImGui::Selectable(e.label.c_str(), false) && !convertJob.active)
                modelLoadRequested.emit(e.path);
        }
    }
    if (ImGui::CollapsingHeader("FBX (转换后加载)"))
    {
        for (const ModelEntry& e : fbxFiles)
        {
            if (ImGui::Selectable(e.label.c_str(), false) && !convertJob.active)
                startConvert(e);
        }
    }
    ImGui::End();
}

void ViewerApp::drawHierarchyPanel()
{
    if (ImGui::CollapsingHeader("Hierarchy (subtree)"))
    {
        static HNode hroot;
        static size_t hForCount = 0;
        static std::string hForPath;
        // Key on the model path AND instance count: two different models can
        // share an instance count, and keying only on the count reused the
        // previous model's hierarchy (same fix as the SceneGraph panel).
        if (hForPath != modelPath || hForCount != model.instanceCount())
        {
            hroot = buildHierarchy();
            hForPath = modelPath;
            hForCount = model.instanceCount();
        }
        std::function<void(const std::string&, const HNode&)> drawNode;
        drawNode = [&](const std::string& label, const HNode& node) {
            ImGui::PushID(label.c_str());
            if (ImGui::SmallButton("S")) {
                if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
                std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0;
                for (uint32_t id : node.ids) { if (id < selectionMask.size() && selectionMask[id]==0u){ selectionMask[id]=1u; ++selectionCount; selectedId=id; } }
                selectionChanged.emit();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("H")) {
                for (uint32_t id : node.ids) if (id < model.instanceCount()) instanceVisibilityChanged.emit(id, false);
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Iso")) {
                if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
                std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0;
                for (uint32_t id : node.ids) { if (id < selectionMask.size() && selectionMask[id]==0u){ selectionMask[id]=1u; ++selectionCount; selectedId=id; } }
                isolateMode = true;
                selectionChanged.emit();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("Sh")) {
                for (uint32_t id : node.ids) if (id < model.instanceCount()) instanceVisibilityChanged.emit(id, true);
            }
            ImGui::SameLine();
            if (node.kids.empty())
            {
                ImGui::Text("%s (%zu)", label.c_str(), node.ids.size());
            }
            else
            {
                const bool open = ImGui::TreeNodeEx("##n", ImGuiTreeNodeFlags_SpanAvailWidth, "%s (%zu)", label.c_str(), node.ids.size());
                if (open)
                {
                    int shown = 0;
                    for (const auto& kv : node.kids)
                    {
                        if (shown++ > 500) { ImGui::Text("..."); break; }
                        drawNode(kv.first, kv.second);
                    }
                    ImGui::TreePop();
                }
            }
            ImGui::PopID();
        };
        ImGui::BeginChild("##tree", ImVec2(0, 180), true);
        int shown = 0;
        for (const auto& kv : hroot.kids)
        {
            if (shown++ > 500) { ImGui::Text("... (%zu more)", hroot.kids.size() - 500); break; }
            drawNode(kv.first, kv.second);
        }
        if (hroot.kids.empty() && !hroot.ids.empty())
            ImGui::Text("(flat) %zu instances", hroot.ids.size());
        ImGui::EndChild();
    }
}

void ViewerApp::drawSceneGraphPanel()
{
    if (ImGui::CollapsingHeader("SceneGraph (nodeId)"))
    {
        static SceneGraph sgHud;
        static std::string sgHudForPath;
        static size_t sgHudForCount = 0;
        // Key on the model path AND instance count: two different
        // models can share an instance count, and keying only on
        // the count reused the previous model's scene graph.
        if (sgHudForPath != modelPath || sgHudForCount != model.instanceCount())
        {
            sgHud = buildSceneGraph(nullptr);
            sgHudForPath = modelPath;
            sgHudForCount = model.instanceCount();
        }
        ImGui::Text("nodes=%zu (DFS ids)", sgHud.nodes.size());
        ImGui::BeginChild("##sg", ImVec2(0, 160), true);
        // Real path-tree: recurse through the children instead of
        // a flat list of numeric node ids.
        const int maxShow = 400;
        int shownN = 0;
        std::function<void(int)> drawSgNode = [&](int ni) {
            if (shownN >= maxShow) return;
            const auto& n = sgHud.nodes[ni];
            if (n.instanceIds.empty() && n.children.empty()) return;
            ImGui::PushID(ni);
            if (ImGui::SmallButton("S")) {
                if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
                std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0;
                for (uint32_t id : n.instanceIds) { if (id < selectionMask.size() && selectionMask[id]==0u){ selectionMask[id]=1u; ++selectionCount; selectedId=id; } }
                selectionChanged.emit();
            }
            ImGui::SameLine();
            if (ImGui::SmallButton("H")) { for (uint32_t id : n.instanceIds) if (id < model.instanceCount()) instanceVisibilityChanged.emit(id, false); }
            ImGui::SameLine();
            if (ImGui::SmallButton("Iso")) {
                if (selectionMask.size() != model.instanceCount()) selectionMask.assign(model.instanceCount(), 0);
                std::fill(selectionMask.begin(), selectionMask.end(), 0u); selectionCount = 0;
                for (uint32_t id : n.instanceIds) { if (id < selectionMask.size() && selectionMask[id]==0u){ selectionMask[id]=1u; ++selectionCount; selectedId=id; } }
                isolateMode = true;
                selectionChanged.emit();
            }
            ImGui::SameLine();
            const fvm::SceneNodeRecord* rec =
                (model.hasSceneNodes() && static_cast<size_t>(ni) < model.sceneNodeCount())
                    ? &model.sceneNodes()[ni] : nullptr;
            const unsigned long long srcId =
                rec ? static_cast<unsigned long long>(rec->sourceId) : 0ull;
            const char* typeName = rec ? elementTypeName(rec->sourceType) : "-";
            const bool open = ImGui::TreeNodeEx("##sgn", ImGuiTreeNodeFlags_SpanAvailWidth,
                "[%d] src=%llu %s inst=%zu %s", ni, srcId, typeName, n.instanceIds.size(),
                n.path.empty() ? "(root)" : n.path.c_str());
            ++shownN;
            if (open) {
                for (int child : n.children) drawSgNode(child);
                ImGui::TreePop();
            }
            ImGui::PopID();
        };
        if (sgHud.root >= 0) drawSgNode(sgHud.root);
        if ((int)sgHud.nodes.size() > shownN)
            ImGui::Text("... (%zu more)", sgHud.nodes.size() - (size_t)shownN);
        ImGui::EndChild();
    }
}

void ViewerApp::drawHud()
{
    // --- HUD -------------------------------------------------------------
    // --no-hud skips the whole ImGui frame: screenshots for A/B visual
    // comparison must not carry HUD text, and it removes HUD cost from
    // headless benchmarks.
    // The HUD is never sliced: it is the user's only control surface, and
    // hiding it under load (e.g. right after selecting a model) reads as
    // the UI disappearing. The frame budget steers streaming/IO instead.
    if (!hudReady || !features.is(viewer::Feature::Hud)) return;

    FVM_SCOPED_TIMER("hud");
    viewer::beginImGuiFrame();

    runLodProbe();
    drawStatisticsPanel();
    drawLoadPanel();

    ImGui::Render();
    // Vertex count of the HUD draw data: 0 means ImGui has no visible
    // windows (the HUD is gone at the source, not at the GL layer).
    lastImGuiVtx = static_cast<int>(ImGui::GetDrawData()->TotalVtxCount);
    // Defensive state reset before compositing: a model load or an
    // eviction path may leave an offscreen FBO bound, a stale viewport
    // or a disabled color mask. ImGui would still emit vertices but
    // they would be invisible or drawn into the wrong target.
    g->glBindFramebuffer(GL_FRAMEBUFFER, 0);
    ::glViewport(0, 0, width, height);
    ::glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    ::glDisable(GL_DEPTH_TEST);
    ::glDepthMask(GL_FALSE);
    ::glDisable(GL_CULL_FACE);
    ::glDisable(GL_SCISSOR_TEST);
    ImGui_ImplOpenGL3_RenderDrawData(ImGui::GetDrawData());
    // Restore the scene state the next frame expects (the reset above
    // deliberately changed it; the ImGui backend restores to those
    // changed values, not to the scene's).
    ::glEnable(GL_DEPTH_TEST);
    ::glDepthMask(GL_TRUE);
    if (backfaceCulling) ::glEnable(GL_CULL_FACE);
}

} // namespace viewer
