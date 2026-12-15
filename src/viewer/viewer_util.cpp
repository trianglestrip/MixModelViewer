#include "viewer_util.h"
#include "frustum.h"

#include <psapi.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>

double processRssMb()
{
    static PROCESS_MEMORY_COUNTERS counters = {};
    counters.cb = sizeof(counters);
    const HANDLE self = GetCurrentProcess();
    if (GetProcessMemoryInfo(self, &counters, sizeof(counters)))
        return counters.WorkingSetSize / (1024.0 * 1024.0);
    return -1.0;
}

void printProperties(const gpu::PropertyQuery& pq, uint32_t id)
{
    if (!pq.has(id))
    {
        std::printf("[pick] no property record for instance %u\n", id);
        return;
    }
    const std::string_view name = pq.name(id);
    std::printf("[pick] instance %u: %.*s\n", id,
                static_cast<int>(name.size()), name.data());
    const size_t count = pq.valueCount(id);
    for (size_t i = 0; i < count; ++i)
    {
        const fvm::PropertyStore::Value v = pq.value(id, i);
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
        if (fvm::boxInFrustum(frustum, tiles[t].minAabb, tiles[t].maxAabb))
            ++visible;
    }
    return visible;
}

std::vector<ModelEntry> scanModelDirectory(const std::string& dir, bool fbx)
{
    std::vector<ModelEntry> out;
    std::error_code ec;
    for (const auto& de : std::filesystem::directory_iterator(dir, ec))
    {
        if (!de.is_regular_file()) continue;
        std::string ext = de.path().extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(c));
        if (ext != (fbx ? ".fbx" : ".fvm")) continue;
        out.push_back({de.path().string(), de.path().filename().string(), fbx});
    }
    std::sort(out.begin(), out.end(), [](const ModelEntry& a, const ModelEntry& b) {
        return a.label < b.label;
    });
    return out;
}

void pauseIfInteractive()
{
    std::system("pause");
}

const char* elementTypeName(uint32_t type)
{
    // ufbx_element_type values used by the scene-node section. Names are the
    // short form shown in the HUD; anything else is "other".
    switch (type)
    {
    case 1: return "node";   // UFBX_ELEMENT_NODE
    case 2: return "mesh";   // UFBX_ELEMENT_MESH
    case 3: return "light";  // UFBX_ELEMENT_LIGHT
    case 4: return "camera"; // UFBX_ELEMENT_CAMERA
    case 5: return "bone";   // UFBX_ELEMENT_BONE
    default: return "other";
    }
}

void printUsage()
{
    std::fprintf(stderr,
        "Usage: fvm_viewer <model.fvm | model.fbx> [--benchmark <seconds>] "
        "[--benchmark-frames <n>] "
        "[--all-tiles] [--pick-test] [--validate] "
        "[--box-select-test <x0> <y0> <x1> <y1>] "
        "[--orbit-distance-scale <f>] [--hud-font-size <px>] "
        "[--profile-log <path.csv>] "
        "[--switch-to <model> --after <seconds>] [--isolate-test] [--ssao-test] "
        "[--taa|--no-taa] [--ibl|--no-ibl] "
        "[--vram-budget-mb <n>|--vram-budget-auto] "
        "[--geom-slab-slots <n> [--geom-slab-chunk-geoms <n>]] "
        "[--instance-pool-slots <n>] [--chunk-load-budget <n>] "
        "[--inst-residency-test] [--geom-residency-test] "
        "[--hiz-retest [--hiz-retest-max <n>]] [--hiz-rescue] "
        "[--no-cap-evict-visible] [--cull-moving|--no-cull-moving] [--cull-moving-mult <f>] "
        "[--center-priority|--no-center-priority] [--center-coverage <f>] "
        "[--coverage-priority|--no-coverage-priority] "
        "[--select-priority|--no-select-priority] "
        "[[--oit|--no-oit] [--render-scale <f|auto>] "
        
        "[--bg <r> <g> <b>] [--light-dir <x> <y> <z>] [--light-intensity <f>] "
        "[--fog <start> <end>] [--fog-color <r> <g> <b>] [--no-fog] "
        "[--clip-axis x|y|z] [--clip-value <world>] [--clip-invert] [--no-clip]\n"
        "Optimization switches (see features.h / FVM_VIEWER_FEATURES): "
        "[--gpu-hiz|--no-hiz] [--no-hud] [--frame-hash] [--motion-test|"
        "--no-telemetry] [--no-present] [--lod-probe] [--lod-px <f>] "
        "[--lod-proxy-px <f>|--no-lod-proxy] "
        "[--max-active <n>|--no-eviction] [--backface|--no-backface] "
        "[--alpha-blend|--no-alpha-blend] [--edges|--no-edges] "
        "[--msaa|--no-msaa] [--msaa-samples <n>] [--ssao|--no-ssao] [--ssao-radius <r>] "
        "[--display shaded|edges|wireframe|mono] "
        "[--target-fps <fps>|--no-target-fps] "
        "[--budget <n>|--fixed-budget|--adaptive-budget] "
        "[--cost-budget|--no-cost-budget] [--cost-cap|--no-cost-cap] "
        "[--interactive-budget|--no-interactive-budget] [--occlusion-rescue <updates>] "
        "[--evict-cooldown <updates>] "
        "[--no-jump-burst] [--no-frustum] [--offscreen] "
        "[--env <preset|file.hdr>] [--no-env-bg]\n"
        "[--pbr-rough <0-1>] [--pbr-metal <0-1>]\n"
        "Environment IBL: --env <studio|sunset|overcast|night|file.hdr> loads an\n"
        "equirectangular environment for diffuse SH irradiance, split-sum specular\n"
        "(prefiltered cubemap + BRDF LUT) and the sky background; --no-env-bg keeps\n"
        "the solid clear color. Default: studio (--env none restores the old\n"
        "procedural SH ambient and solid background).\n"
        "PBR shading (GGX specular + ACES tone mapping + gamma-correct output) "
        "is always on; --pbr-rough/--pbr-metal tune the material response.\n"
        "LOD proxy: while the camera interacts, instances below --lod-proxy-px "
        "projected pixels (default 50.0) draw as 12-triangle AABB boxes; idle "
        "frames always draw full geometry, so the resting image is unchanged. "
        "--lod-proxy-px 0 or --no-lod-proxy disables the degrade.\n"
        "Edges: --edges draws converter-extracted boundary/crease lines "
        "(FVM section 13; depth writes off, so depth hashes are unchanged).\n"
        "MSAA: --msaa requests 8x samples for the default framebuffer "
        "(--msaa-samples <n> overrides); Hi-Z and --frame-hash are disabled "
        "while multisampling is active because both read single-sample depth.\n"
        "Display: --display wireframe rasterizes the triangle pass as lines; "
        "--display mono keeps lighting with a neutral albedo; --display edges "
        "is shaded + feature edges (same as --edges).\n"
        "SSAO (on by default; --no-ssao disables, --ssao-radius <world units>, "
        "default 0.6): depth-only screen-space ambient occlusion, multiplied over "
        "the finished frame; disabled while MSAA is active because it reads "
        "single-sample depth.\n"
        "TAA (on by default; --no-taa disables): history ping-pong with velocity "
        "reprojection, variance clipping and a steady Halton jitter; enables MRT + "
        "the offscreen scene target. MSAA is disabled while TAA is on.\n"
        "IBL (on by default; --no-ibl disables): image-based ambient light from\n"
        "the selected environment map (diffuse SH + split-sum specular);\n"
        "--env none falls back to the procedural-sky SH ambient.\n"
        "VRAM budget (--vram-budget-mb/--vram-budget-auto) caps the instance pool, "
        "texture layers and (when viable) enables the chunked geometry slab LRU; "
        "--geom-slab-slots forces an explicit slab cap. --inst-residency-test / "
        "--geom-residency-test verify eviction and reload.\n"
        "View: --bg <r> <g> <b> (0-1 clear color), --light-dir <x> <y> <z> "
        "(world key-light direction, default 0.45 0.8 0.35), "
        "--light-intensity <f> (default 2.6). HUD has a color picker and slider.\n"
        "Fog: --fog <start> <end> blends the shaded color by camera distance "
        "toward --fog-color <r> <g> <b> (default background); --no-fog disables.\n"
        "Section plane: --clip-axis x|y|z enables the plane, --clip-value "
        "<world> positions it, --clip-invert removes the other side; the cull "
        "pass rejects fully clipped instances, the fragment stage discards the "
        "rest. --no-clip disables.\n"
        "Budget: adaptive AIMD on measured GPU draw time is the default; the "
        "shrink/grow deadzone scales from the target fps (--target-fps <fps>, "
        "default 60; 0 or --no-target-fps falls back to the fixed 13.0/10.5 ms "
        "deadzone). --budget <n> pins the per-frame streaming budget and "
        "disables the AIMD; --fixed-budget is --budget 4096; --adaptive-budget "
        "re-enables the adaptive controller after --fixed-budget/--budget.\n"
        "A .fbx path is converted with fbx2fvm.exe automatically before "
        "opening (output lands next to this exe as uicli_<name>.fvm).\n"
        "Without a model argument the viewer starts empty with a file picker; "
        "select an FVM in the HUD panel (FBX entries are converted on demand).\n"
        "Controls: LMB press sets the orbit centre (view unchanged), "
        "LMB drag orbit, LMB click pick+highlight, Ctrl+click toggle selection, "
        "MMB drag pan, wheel zoom at cursor, "
        "F refocus on model bounds center, H hide selected, I isolate selection, "
        "C clear selection, R restore, P properties, ESC quit.\n"
        "--switch-to drives that same HUD-click load path headlessly after a "
        "delay, for CI/verification without GUI input.\n");
}
