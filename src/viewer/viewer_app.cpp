#include "viewer_app.h"

#include <filesystem>

namespace viewer {

std::string ViewerApp::convertFbx(const std::string& fbxPath)
{
    const std::string stem = std::filesystem::path(fbxPath).stem().string();
    const std::string converted = exeDir + "/uicli_" + stem + ".fvm";
    // CreateProcessA may mutate the command line in place (LPSTR param),
    // so the buffer must stay mutable.
    std::string cmdline = "\"" + exeDir + "/fbx2fvm.exe\" \"" + fbxPath
                        + "\" \"" + converted + "\" --threads 12";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0,
                        nullptr, exeDir.c_str(), &si, &pi))
    {
        std::fprintf(stderr, "[fvm_viewer] failed to launch %s/fbx2fvm.exe\n", exeDir.c_str());
        return {};
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exitCode = 0;
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    if (exitCode != 0)
    {
        std::fprintf(stderr, "[fvm_viewer] fbx2fvm conversion failed for %s (exit %lu)\n",
                     std::filesystem::path(fbxPath).filename().string().c_str(),
                     static_cast<unsigned long>(exitCode));
        return {};
    }
    return converted;
}

void ViewerApp::updateCullState(const fvm::Model& m) {
    const uint16_t hf = m.header().flags;
    const bool unified = (hf & fvm::kFlagWindingUnified) != 0;
    const bool mirrored = (hf & fvm::kFlagHasMirrored) != 0;
    // A model whose every geometry is watertight cannot have single-sided
    // faces, so culling is safe even though the global default is off. An
    // explicit --backface/--no-backface wins.
    const bool allClosed = (hf & fvm::kFlagAllClosed) != 0;
    const bool autoBackface = allClosed && !features.backfaceExplicit;
    const bool wantBackface = features.is(viewer::Feature::BackfaceCulling) || autoBackface;
    backfaceCulling = unified && !mirrored && wantBackface;
    const char* reason = !wantBackface ? "cli-disabled"
                       : !unified ? "legacy-file"
                       : mirrored ? "mirrored-instances"
                       : autoBackface ? "all-closed" : "winding-unified";
    ::glCullFace(GL_BACK);
    ::glFrontFace(GL_CCW);
    if (backfaceCulling) ::glEnable(GL_CULL_FACE);
    else ::glDisable(GL_CULL_FACE);
    std::printf("[fvm_viewer] backface culling: %s (%s)\n",
                backfaceCulling ? "on" : "off", reason);
}

bool ViewerApp::createModelObjects(std::string* err) {
    if (pipeline) pipeline->release(g);
    pipeline = std::make_unique<gpu::Pipeline>(model);
    // Out-of-core slice: the gather/slot buffers never need more slots than
    // the working-set limit (at most maxActive instances can be active).
    // --all-tiles is the full reference, so it keeps the full capacity.
    pipeline->setGatherSlotCap(allTiles ? 0u
                              : static_cast<uint32_t>(std::min<size_t>(features.maxActive, 0xFFFFFFFFu)));
    if (!pipeline->initialize(g, err))
    {
        pipeline.reset();
        return false;
    }
    // Environment IBL is per-Pipeline state (textures + SH projection), so it
    // is re-applied after every model load / HUD model switch.
    pipeline->setEnvironmentBackground(envBackground);
    if (!env.empty() && env != "none")
    {
        std::string envError;
        if (!pipeline->setEnvironment(g, env, &envError))
            std::fprintf(stderr, "[env] %s\n", envError.c_str());
        else
            std::printf("[env] %s (background %s)\n", env.c_str(),
                        envBackground ? "on" : "off");
    }
    scheduler = std::make_unique<gpu::ProgressiveScheduler>(
        model, allTiles ? model.instanceCount() + 1 : 4096);
    activeCostCap = 0.0;
    // --all-tiles is the full-activation reference (validate/benchmark):
    // working-set caps would silently truncate it, so disable them there.
    scheduler->setMaxActive(allTiles ? 0 : features.maxActive);
    scheduler->setHardMaxActive(hardMaxActive);
    scheduler->setCostWeightedBudget(features.is(Feature::CostBudget));
    scheduler->setCostEfficiencyOrder(costOrder);
    scheduler->setOcclusionRescueFrames((uint32_t)occlusionRescueFrames);
    scheduler->setOcclusionHoldFrames(occlusionHoldFrames);
    scheduler->setEvictCooldownFrames((uint32_t)evictCooldownFrames);
    scheduler->setCullWhileMoving(cullMoving);
    scheduler->setCullMovingMultiplier(cullMovingMult);
    scheduler->setCapEvictVisible(capEvictVisible);
    scheduler->setCenterPriority(centerPriority);
    scheduler->setCoveragePriority(coveragePriority);
    scheduler->setCoverageFromDrawn(coverageFromDrawn);
    pipeline->setOitEnabled(oit);
    pipeline->setRenderScale(renderScale);
    scheduler->setCenterCoverageRadius(centerCoverage);
    pipeline->setHizRescue(hizRescue);
    pipeline->setDeferUpload(deferUpload);
    properties = std::make_unique<gpu::PropertyQuery>(model);
    if (geomSlabSlots > 0) {
        uint32_t slabSlots = (uint32_t)geomSlabSlots;
        const uint32_t slabChunkGeoms = (uint32_t)geomSlabChunkGeoms;
        if (validate)
        {
            // --validate is the reference mode (same idea as --all-tiles
            // disabling maxActive): a deliberately capped slab only draws
            // the resident chunks, which makes hide-instance fail for
            // instances elsewhere. Size the slab for every chunk so the
            // gate validates the full geometry path; the capped behaviour
            // stays available outside the gate.
            const uint32_t chunkCount =
                (uint32_t)((model.geometryCount() + slabChunkGeoms - 1) / slabChunkGeoms);
            slabSlots = std::max(slabSlots, chunkCount);
        }
        if (!pipeline->initGeometrySlab(g, slabChunkGeoms, slabSlots)) {
            if (err) *err = "initGeometrySlab failed";
            pipeline.reset();
            return false;
        }
    }
    return true;
}

void ViewerApp::applyVramBudget(osg::GLExtensions* gl) {
    uint64_t budgetBytes = 0;
    if (vramBudgetAuto) {
        GLint availKb = 0;
        ::glGetIntegerv(0x9049 /*GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX*/, &availKb);
        if (availKb > 0) {
            budgetBytes = (uint64_t)availKb * 1024ull * 60ull / 100ull; // 60% of current available
            std::printf("[vram] auto budget: available=%d MB -> budget=%.1f MB\n", (int)(availKb/1024), budgetBytes/(1024.0*1024.0));
        } else {
            return;
        }
    } else if (vramBudgetMb > 0) {
        budgetBytes = static_cast<uint64_t>(vramBudgetMb) * 1024ull * 1024ull;
    } else {
        return;
    }
    if (!pipeline) return;
    const auto memory = pipeline->memoryReport();
    const uint64_t used = memory.glBufferBytes;
    const auto& gr = pipeline->geometryResidency();
    const uint64_t fixedNoInst = (used > (uint64_t)pipeline->instanceResidency().poolBytes()) ? (used - (uint64_t)pipeline->instanceResidency().poolBytes()) : 0ull;
    std::printf("[vram] buffers=%.1f MB (fixed+geom=%lluKB geom=%zuKB instPool=%.2fMB tex=%.2fMB) budget=%.1f MB geomResident=%d\n",
        used / (1024.0 * 1024.0),
        (unsigned long long)(fixedNoInst/1024ull), gr.bytes/1024, pipeline->instanceResidency().poolBytes()/(1024.0*1024.0),
        memory.textureBytes/(1024.0*1024.0),
        budgetBytes/(1024.0*1024.0), (int)gr.resident);
    // Real instance-pool cap from VRAM budget (chunk residency).
    const auto& ir = pipeline->instanceResidency();
    if (ir.chunkSize > 0 && ir.chunkCount > 0) {
        const uint64_t instPoolBytes = (uint64_t)ir.poolBytes();
        const uint64_t fixedBytes = (used > instPoolBytes) ? (used - instPoolBytes) : 0ull;
        if (budgetBytes > fixedBytes) {
            const uint64_t avail = budgetBytes - fixedBytes;
            const uint64_t chunkBytes = (uint64_t)ir.chunkSize * (uint64_t)sizeof(fvm::Instance);
            uint32_t slots = (uint32_t)std::max<uint64_t>(1ull, std::min<uint64_t>((uint64_t)ir.chunkCount, avail / std::max<uint64_t>(1ull, chunkBytes)));
            if (slots < ir.slotCount) {
                pipeline->setInstancePoolSlots(slots);
                const auto& ir2 = pipeline->instanceResidency();
                std::printf("[vram] inst-pool capped: slots=%u/%u poolMB=%.2f\n", ir2.slotCount, ir2.chunkCount, ir2.poolBytes()/(1024.0*1024.0));
            }
        }
    }
    uint64_t used2 = pipeline->memoryReport().glBufferBytes;
    bool slabSkipped = false;
    // Budget-driven geometry LRU: with a budget set, replace the one-shot
    // whole-buffer eviction with the chunked slab whenever geometry can be
    // split into more than one chunk (the slab keeps high-priority chunks
    // resident and evicts LRU). Single-chunk geometry keeps the one-shot
    // path below - there is nothing to LRU.
    if (used2 > budgetBytes && geomSlabSlots <= 0 && !pipeline->geometryResidency().chunked) {
        const auto& ir2 = pipeline->instanceResidency();
        const uint64_t instPoolBytes2 = (uint64_t)ir2.poolBytes();
        const uint64_t geomBytes = (uint64_t)model.positionBytes() + model.normalBytes() + model.indexBytes() + model.edgeBytes();
        const uint64_t fixedNoGeomInst = (used2 > instPoolBytes2 + geomBytes) ? (used2 - instPoolBytes2 - geomBytes) : 0ull;
        if (budgetBytes > fixedNoGeomInst && geomBytes > 0 && model.geometryCount() > 1) {
            const uint64_t availGeom = budgetBytes - fixedNoGeomInst;
            const uint32_t chunkGeom = 1;
            const uint32_t chunkCount = model.geometryCount();
            // A slot is sized to the LARGEST chunk, so divide the available
            // geometry budget by that, not by the average chunk size -
            // otherwise slots x max-chunk silently exceeds the budget.
            // The chunk table must exist before it can be measured; the
            // real init below reconfigures with the final slot count.
            pipeline->configureGeometrySlab(chunkGeom, 1);
            const size_t slotBytes = pipeline->geometrySlabSlotBytes();
            const uint32_t perTileChunks = pipeline->geometryMaxChunksPerTile();
            uint32_t slots = slotBytes > 0
                ? (uint32_t)std::max<uint64_t>(1ull, std::min<uint64_t>(chunkCount, availGeom / slotBytes))
                : chunkCount;
            // A slot is sized to the largest chunk, so a validate-mode slab
            // with one slot per chunk pads every chunk to max size and
            // explodes memory (25k chunks x 5.9 MB on S1). Reference mode
            // keeps the full-size buffers instead.
            // A slab that cannot hold a meaningful fraction of one tile's
            // chunk set thrashes: every chunk it loads evicts the one it just
            // uploaded (S1_Combined at 128 MB measured 6.7 fps at 150 ms).
            const bool hopeless = perTileChunks > 0 &&
                static_cast<uint64_t>(slots) * 4ull < static_cast<uint64_t>(perTileChunks);
            if (validate || hopeless) {
                pipeline->cancelGeometrySlabConfig();
                slabSkipped = true;
                std::printf("[vram] auto geom-slab skipped: slots=%u per-tile chunks=%u%s; keeping full geometry\n",
                    slots, perTileChunks,
                    validate ? " (validate reference mode)" : " (would thrash)");
            } else if (pipeline->initGeometrySlab(gl, chunkGeom, slots)) {
                used2 = pipeline->memoryReport().glBufferBytes;
                std::printf("[vram] auto geom-slab (LRU): chunks=%u slots=%u per-tile=%u budgetGeom=%.2fMB\n",
                    chunkCount, slots, perTileChunks, availGeom/(1024.0*1024.0));
            }
        }
    }
    if (used2 > budgetBytes) {
        // Budget-driven geometry eviction (LRU/one-shot): free geometry when still over budget.
        // Only evict when that actually brings the footprint under budget:
        // evicting a few KB while the fixed+instance pool alone exceeds the
        // budget would disable rendering (geomBudgetEvicted) without helping.
        const auto& gr = pipeline->geometryResidency();
        const uint64_t geomBytesNow = (uint64_t)model.positionBytes() + model.normalBytes() +
                                      model.indexBytes() + model.edgeBytes();
        const bool evictionHelps = geomBytesNow < used2 &&
                                   (used2 - geomBytesNow) <= budgetBytes;
        if (slabSkipped && gr.resident) {
            // Evicting the only copy of the geometry would leave the render
            // path with nothing to draw (geomBudgetEvicted early-out = black
            // frame) until the next model load. Keep it and report the
            // over-budget state; the optional-target reductions below still
            // apply.
            std::printf("[vram] keeping full geometry over budget (slab skipped)\n");
        }
        if (gr.resident && gr.bytes > 0 && used2 > budgetBytes && !gr.chunked && !slabSkipped && evictionHelps) {
            pipeline->evictGeometryBuffers(gl);
            pipeline->setGeomBudgetEvicted(true);
            used2 = (pipeline->memoryReport().glBufferBytes > gr.bytes) ? (pipeline->memoryReport().glBufferBytes - gr.bytes) : 0;
            std::printf("[vram] budget evicted geometry: bytes=%zu\n", gr.bytes);
        }
    } else {
        // Budget allows geometry: clear budget-evict flag (will reload on demand).
        if (pipeline->geomBudgetEvicted()) pipeline->setGeomBudgetEvicted(false);
    }
    const uint64_t used3 = pipeline->memoryReport().glBufferBytes;
    if (used3 > budgetBytes)
    {
        if (!vramPolicyApplied)
        {
            // Remember the user's configuration before the policy rewrites it.
            vramPolicyApplied = true;
            vramPrevHiz = features.is(viewer::Feature::HizOcclusion);
            vramPrevSsao = features.is(viewer::Feature::Ssao);
            vramPrevMaxActive = features.maxActive;
        }
        // Residency/reclaim policy: drop optional GPU targets/features and
        // tighten working set so the draw/cull working footprint stays bounded.
        features.set(viewer::Feature::HizOcclusion, false);
        features.set(viewer::Feature::Ssao, false);
        features.maxActive = std::min<size_t>(features.maxActive, 200000);
        if (scheduler) { scheduler->setMaxActive(allTiles ? 0 : features.maxActive); scheduler->setHardMaxActive(hardMaxActive); scheduler->setCostWeightedBudget(features.is(Feature::CostBudget)); }
        if (gl) pipeline->releaseOptionalGpuResources(gl);
        // Texture residency is per layer: keep one layer per pool instead
        // of dropping the arrays (the page tables remap entries).
        if (gl && pipeline->memoryReport().textureArraysCreated)
            pipeline->setTexturePoolSlots(gl, 1);
        std::printf("[vram] over budget: disabled HiZ/SSAO, capped maxActive=%zu, released optional GPU targets\n", features.maxActive);
    }
    else if (vramPolicyApplied)
    {
        // This model fits the budget again: undo the policy instead of
        // keeping Hi-Z/SSAO off and maxActive capped for the rest of the
        // session (the previous model's overage must not leak here).
        features.set(viewer::Feature::HizOcclusion, vramPrevHiz);
        features.set(viewer::Feature::Ssao, vramPrevSsao);
        features.maxActive = vramPrevMaxActive;
        if (scheduler) { scheduler->setMaxActive(allTiles ? 0 : features.maxActive); scheduler->setHardMaxActive(hardMaxActive); scheduler->setCostWeightedBudget(features.is(Feature::CostBudget)); }
        vramPolicyApplied = false;
        std::printf("[vram] under budget: restored HiZ=%d SSAO=%d maxActive=%zu\n",
                    vramPrevHiz ? 1 : 0, vramPrevSsao ? 1 : 0, features.maxActive);
    }
}

void ViewerApp::applyFeatureConfig(const FeatureConfig& cfg) {
    const float pixelScaleForConfig =
        static_cast<float>(height) / (2.0f * std::tan(0.45f));
    if (pipeline)
    {
        pipeline->setFrustumCulling(cfg.is(viewer::Feature::FrustumCulling));
        pipeline->setHiZEnabled(cfg.is(viewer::Feature::HizOcclusion));
        pipeline->setHizRetest(hizRetest, (uint32_t)hizRetestMax);
        pipeline->setLodThreshold(cfg.lodPx, pixelScaleForConfig);
        pipeline->setAlphaBlend(cfg.is(viewer::Feature::AlphaBlend));
        pipeline->setEdgesEnabled(cfg.is(viewer::Feature::Edges));
        pipeline->setDisplayMode(displayMode);
        pipeline->setOffscreenTargets(offscreenTargets || features.is(viewer::Feature::FrameHash));
        pipeline->setDepthPrepass(depthPrepass);
        pipeline->setMrtEnabled(mrtEnabled);
        pipeline->setTaaEnabled(taaEnabled);
        if (instancePoolSlots > 0) pipeline->setInstancePoolSlots((uint32_t)instancePoolSlots);
        if (chunkLoadBudget > 0) pipeline->setInstanceMaxLoadsPerFrame((uint32_t)chunkLoadBudget);
        pipeline->setSsaoEnabled(cfg.is(viewer::Feature::Ssao));
        pipeline->setSsaoRadius(cfg.ssaoRadius);
    pipeline->setSsaoQuality(ssaoSlices, ssaoSteps);
    pipeline->setSsaoIntensity(ssaoIntensity);
        // Image-based ambient: SH irradiance of the procedural sky.
        pipeline->setSkyAmbient(cfg.is(viewer::Feature::Ibl) ? 1.0f : 0.0f);
    }
    if (scheduler) { scheduler->setMaxActive(allTiles ? 0 : cfg.maxActive); scheduler->setHardMaxActive(hardMaxActive); scheduler->setCostWeightedBudget(cfg.is(viewer::Feature::CostBudget)); }
    budgetController.setInteractiveBudget(interactiveBudget);
    budgetController.configure(cfg);
}

void ViewerApp::refreshFileLists() {
    fvmFiles.clear();
    fbxFiles.clear();
    for (const auto& e : scanModelDirectory(repoAssets + "/models", true)) fbxFiles.push_back(e);
    for (const auto& e : scanModelDirectory(repoAssets + "/models/external", true)) fbxFiles.push_back(e);
    for (const auto& e : scanModelDirectory(repoAssets + "/output", false)) fvmFiles.push_back(e);
    // Everything next to the exe (uigen_/uicli_ conversion products and
    // any FVM the user dropped there) is directly loadable too.
    for (const auto& e : scanModelDirectory(exeDir, false)) fvmFiles.push_back(e);
    std::printf("[fvm_viewer] file list: %zu FVM, %zu FBX\n", fvmFiles.size(), fbxFiles.size());
}

void ViewerApp::startConvert(const ModelEntry& entry) {
    if (convertJob.active) return;
    const std::string stem = std::filesystem::path(entry.path).stem().string();
    const std::string out = exeDir + "/uigen_" + stem + ".fvm";
    // CreateProcessA may mutate the command line in place, so the buffer
    // must not be const (LPSTR param).
    std::string cmdline = "\"" + exeDir + "/fbx2fvm.exe\" \"" + entry.path + "\" \"" + out + "\" --threads 12";
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    if (CreateProcessA(nullptr, cmdline.data(), nullptr, nullptr, FALSE, 0,
                       nullptr, exeDir.c_str(), &si, &convertJob.pi))
    {
        convertJob.active = true;
        convertJob.outputPath = out;
        std::printf("[hud] converting %s ...\n", entry.label.c_str());
    }
    else
    {
        std::printf("[hud] failed to launch fbx2fvm.exe\n");
    }
}

bool ViewerApp::loadModel(const std::string& path) {
    const auto loadStart = std::chrono::high_resolution_clock::now();
    fvm::Model fresh;
    std::string err;
    if (!fresh.open(path, &err))
    {
        std::printf("[hud] load failed: %s\n", err.c_str());
        return false;
    }
    // Keep the current model alive until the replacement is fully built:
    // createModelObjects releases the old pipeline first, so a failure
    // mid-swap would otherwise leave "new model + null pipeline + old
    // scheduler" (which then crashed the exit summary). On failure the
    // previous model is moved back and its objects rebuilt.
    fvm::Model previous = std::move(model);
    model = std::move(fresh);
    if (!createModelObjects(&err))
    {
        std::printf("[hud] pipeline re-init failed: %s\n", err.c_str());
        model = std::move(previous);
        std::string restoreErr;
        if (!createModelObjects(&restoreErr))
        {
            std::printf("[hud] failed to restore previous model: %s\n",
                        restoreErr.c_str());
            pipeline.reset();
            scheduler.reset();
        }
        return false;
    }
    applyVramBudget(g);
    bus.configChanged.emit(features);
    // The TAA history belongs to the previous model: keeping it would blend
    // the old image into the new one for ~0.9^n frames (ghosting).
    if (pipeline) pipeline->resetTaaHistory();
    modelPath = path;
    const double loadTotalMs = std::chrono::duration<double, std::milli>(
        std::chrono::high_resolution_clock::now() - loadStart).count();
    std::printf("[hud] loaded %s (instances=%zu tiles=%zu) in %.1f ms\n",
                std::filesystem::path(path).filename().string().c_str(),
                model.instanceCount(), model.tileCount(), loadTotalMs);
    // Post-load work (cull state, budget reset, camera refit, selection
    // reset, stats) runs in modelLoaded slots - see connectSlots().
    modelLoaded.emit(path);
    return true;
}

void ViewerApp::requestModelLoad(const std::string& path) {
    std::lock_guard<std::mutex> lock(loadRequestMutex);
    loadRequestPath = path;
    loadInProgress.store(true);
    loadArmed = false;
}

std::string ViewerApp::takeLoadRequest() {
    std::lock_guard<std::mutex> lock(loadRequestMutex);
    std::string path = std::move(loadRequestPath);
    loadRequestPath.clear();
    return path;
}

void ViewerApp::refitCameraToModel()
{
    const vec3 c = {
        (model.header().min[0] + model.header().max[0]) * 0.5f,
        (model.header().min[1] + model.header().max[1]) * 0.5f,
        (model.header().min[2] + model.header().max[2]) * 0.5f
    };
    radius = 0.5f * std::sqrt(
        (model.header().max[0] - model.header().min[0]) * (model.header().max[0] - model.header().min[0]) +
        (model.header().max[1] - model.header().min[1]) * (model.header().max[1] - model.header().min[1]) +
        (model.header().max[2] - model.header().min[2]) * (model.header().max[2] - model.header().min[2]));
    minDistance = std::max(radius * 0.01f, 0.001f);
    camera.focus = c;
    camera.pivot = c;
    camera.distance = std::max(
        fitViewDistance(model.header().min, model.header().max,
                        static_cast<float>(width),
                        static_cast<float>(height), 0.9f, camera.pitch) *
            orbitDistanceScale,
        1.0f);
    modelCenter = c;
    modelDefaultDistance = camera.distance;
}

void ViewerApp::resetSelectionForModel()
{
    selectedId = 0xffffffffu;
    // Multi-select belongs to the previous model: drop the mask and the
    // isolate flag so the scene never opens half-selected. The pipeline
    // upload + isolate flag ride on selectionChanged.
    selectionMask.assign(model.instanceCount(), 0);
    selectionCount = 0;
    isolateMode = false;
    selectionChanged.emit();
}

void ViewerApp::connectSlots()
{
    // All signal subscriptions in one place. Connection order = emit order
    // for modelLoaded: stats first, then cull state, budget, camera, selection.
    _slotConnections.push_back(modelLoaded.connect([this](const std::string&) {
        // Recompute the cached triangle count for the newly loaded model and
        // clear counters that still describe the previous frame/model.
        modelStats = computeModelStats(model);
        lastFrameVisible = 0;
    }));
    _slotConnections.push_back(modelLoaded.connect([this](const std::string&) {
        // The new model may have different header flags (e.g. a legacy file
        // without the winding flag) - culling follows the model.
        updateCullState(model);
    }));
    _slotConnections.push_back(modelLoaded.connect([this](const std::string&) {
        budgetController.reset();
        // Reset every frame-time feedback controller: the previous model's
        // working-set cap and its stale frame samples must not carry over.
        instCapSamples.clear();
        instCapStamps.clear();
        instCapValue = 0;
        instCapLastDecisionMs = -1e9;
        costCapOverTargetSamples = 0;
        costCapGrowLockFrame = 0;
        for (double& v : renderScaleHistory) v = 0.0;
        renderScaleHistPos = 0;
        renderScaleHistCount = 0;
        renderScaleLastChange = std::chrono::steady_clock::now() - std::chrono::seconds(10);
        renderScaleCooldownMs = 0.0;
        renderScalePidIntegral = 0.0;
        renderScalePidPrevError = 0.0;
    }));
    _slotConnections.push_back(modelLoaded.connect([this](const std::string&) {
        refitCameraToModel();
    }));
    _slotConnections.push_back(modelLoaded.connect([this](const std::string&) {
        resetSelectionForModel();
    }));
    _slotConnections.push_back(conversionFinished.connect([this]() {
        // The poll block only reports completion; the output path travels
        // through the captured convertJob, which is why the signal carries
        // no arguments.
        refreshFileLists();
        modelLoadRequested.emit(convertJob.outputPath);
    }));
    _slotConnections.push_back(instancePicked.connect([this](uint32_t id) {
        if (properties) printProperties(*properties, id);
    }));
    _slotConnections.push_back(selectionChanged.connect([this]() {
        if (pipeline)
        {
            pipeline->uploadSelection(g, selectionMask.data(), selectionMask.size());
            pipeline->setIsolate(isolateMode);
        }
        // Selection-aware scheduling: hand the scheduler the (deduplicated)
        // tiles that hold selected instances. Rebuilt only on selection
        // changes, so the per-frame cost stays zero.
        if (scheduler)
        {
            std::vector<uint32_t> tiles;
            const fvm::Instance* insts = model.instanceData();
            if (selectionCount > 0 && insts &&
                selectionMask.size() == model.instanceCount())
            {
                uint32_t maxTile = 0;
                for (size_t i = 0; i < model.instanceCount(); ++i)
                    if (selectionMask[i]) maxTile = std::max(maxTile, insts[i].tileId);
                std::vector<uint8_t> seen(maxTile + 1, 0);
                for (size_t i = 0; i < model.instanceCount(); ++i)
                {
                    if (!selectionMask[i]) continue;
                    const uint32_t tile = insts[i].tileId;
                    if (tile > maxTile || seen[tile]) continue;
                    seen[tile] = 1;
                    tiles.push_back(tile);
                }
            }
            scheduler->setSelectedTiles(std::move(tiles));
            scheduler->setSelectPriority(selectPriority);
        }
    }));
    _slotConnections.push_back(instanceVisibilityChanged.connect(
        [this](uint32_t id, bool visible) {
            if (pipeline) pipeline->setVisible(id, visible, g);
        }));
    _slotConnections.push_back(modelLoadRequested.connect(
        [this](const std::string& path) { requestModelLoad(path); }));
}

} // namespace viewer
