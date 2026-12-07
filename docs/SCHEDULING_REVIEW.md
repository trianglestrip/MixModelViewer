# Scheduling Review (2026-12-07)

## Scope
Reviewed current progressive/scheduling path (`gpu::ProgressiveScheduler`, `viewer::BudgetController`, Hi-Z tile occlusion feedback, LOD proxy) and ran motion/validate tests.

## Current strategy (as implemented)

### 1) ProgressiveScheduler (`src/gpu/pipeline.cpp`)
- **Priority**: Navisworks-style `P = f(D,A,V)`.
  - `V` (visibility): AABB-vs-frustum p-vertex test from the current view-projection; off-frustum tiles get priority 0.
  - `A` (area): projected AABB screen-space pixel area (`max((maxX-minX)*(maxY-minY), 1e-3)`); behind-camera-but-intersecting tiles get huge priority (`2e9`).
  - `D` (distance/size fallback): angular-size tie-break (`halfDiag / eyeDistance`) when no view-projection or on ties.
- **Activation**: monotonic. Walks tile order from top every frame (no saved cursor) and activates only new tiles up to per-frame budget.
- **Navigation vs idle**: `_backfill==false` stops at first frustum-rejected tile (off-screen culled outright during interaction); `_backfill==true` allows backfill of remaining tiles in priority order.
- **Occlusion hint (reorder, not drop)**: optional `tileOcclusionMask` (from Hi-Z readback) splits activation into 2 passes (visible-first, then masked-out). Mask never skips tiles; deferred count is telemetry (`occlusion-deferred`).
- **Predictive IO**: Win32 `PrefetchVirtualMemory` for up to 8 upcoming inactive tile instance ranges (mmap warmup). Best-effort.
- **Working-set eviction**: when `_maxActive>0` and active > cap, evicts off-frustum tiles not visible for 3s grace, max 1024/update. On-screen tiles are never evicted.
- **Re-sort trigger**: when no valid order or eye moved beyond 5% scene diagonal (`_resortRadiusSq`).

### 2) BudgetController (`src/viewer/budget_controller.cpp`)
- AIMD on GPU draw+cull median (last 8 samples), deadzone scaled from target FPS (default 60 => shrink > ~13.0ms, grow < ~10.5ms).
- Shrink `*0.85` with cooldown; grow `*1.10+1` when under deadzone and no cooldown.
- Interactive clamp (`budgetFor`) limits streaming while interacting; jump burst temporarily raises budget after camera jump.
- Fixed budget mode available (`--budget/--fixed-budget`).

### 3) Runtime coupling (viewer/pipeline)
- Hi-Z builds depth pyramid and provides per-tile visibility (`tileVisible`) used as ordering hint (not hard cull for activation).
- LOD proxy (`--lod-proxy-px`, default 2) degrades distant/small instances during interaction; idle draws full geometry.
- VRAM policy added: `--vram-budget-mb` reports GL buffer MB and disables HiZ/SSAO + caps maxActive when over budget.

## Test evidence

Commands run (Release build):

```text
python tools/run_gates.py
=> 7/7 passed, frame-hash 0xd5f9527e26868a90

fvm_viewer.exe assets/output/stress_310k.fvm --motion-test --benchmark 6 --no-hud
=> 60.2 fps, active 310000/310000, visible~300k, occlusion-deferred=0, lod-proxy last/max=0
   budget stabilized (eff 4096 during orbit, ctrl ~5.0ms)

fvm_viewer.exe assets/output/pipe_network_1m.fvm --motion-test --benchmark 6 --no-hud
=> 60.3 fps, active 1077600/1077600, visible~620-877k (orbit), occlusion-deferred=0
   lod-proxy last=274987 max=286788, ctrl ~9-10ms, eff down-adapted ~2100-2900

fvm_viewer.exe assets/output/pipe_network_1m.fvm --motion-test --benchmark 4 --no-hud --max-active 300000 (FVM_EVICT_DEBUG=1)
=> max recognized (max=300000), but active rose to ~1.04M; evtotal=0, cand=0, off=37/83
   (off-frustum active tiles existed but none passed 3s grace / most remained in-frustum)

fvm_viewer.exe assets/output/occlusion_walls_proxy.fvm --motion-test --benchmark 6 --no-hud
=> 60.3 fps, active 120000/120000, visible ~117-120k, occlusion-deferred=0

fvm_viewer.exe assets/output/pipe_network_1m.fvm --validate --benchmark 4 --all-tiles --no-hud
=> [validate] cull-outputs PASS visible=903868 submitted=903868 geometries=5
   [validate] hide-instance PASS
```

## Assessment (matches / risks)

Matches expectation:
- Monotonic activation prevents disappearing geometry; priority follows frustum+screen area.
- AIMD keeps frame cost controlled (budget drops during heavy orbit).
- LOD proxy engages on 1M pipe model during interaction (visible cost reduced while moving).
- Occlusion mask is safely used as reorder hint (no starvation design).
- Validate passes on stress/occlusion/pipe_network_1m.

Risks / gaps observed:
- **maxActive is effectively soft under camera motion**: on-screen tiles are never evicted and off-screen candidates need 3s grace; orbit can keep active far above cap (observed ~1.04M with maxActive 300k). Good for no-pop, weak for strict memory residency.
- **No cost model per tile**: budget is instance-count based, not GPU cost/triangle/texture/pixel cost weighted.
- **No explicit VRAM chunk residency manager** (only mmap range PrefetchVirtualMemory; geometry/instance SSBOs are monolithic).
- **Occlusion is reorder-only**: safe, but does not save activation cost for long-occluded regions except via lower pass order; candidates still eventually backfilled.
- **Single global resort threshold** (5% diagonal) is simple; may resort too often/too rarely depending on scene scale.

## GitHub / external techniques to reference

1. **Unity-Technologies/com.unity.virtualmesh** (181 stars, updated 2026-12-04)
   - GPU-driven virtual geometry, triangle cluster LODs, **two-pass occlusion culling**, compute/indirect draw.
   - Relevant idea: split visibility into first-pass (previous occlusion state) + disocclusion/second pass; depth pyramid reused for culling. Fits our Hi-Z tile visibility path.
   - https://github.com/Unity-Technologies/com.unity.virtualmesh

2. **whlee503/ue5-gpu-driven-culling** (UE 5.7, HZB occlusion + indirect draw benchmark)
   - Explicit 1-pass vs **2-pass HZB**: pass1 cull with previous-frame HZB and collect candidates; draw; rebuild HZB from drawn depth; pass2 re-test only candidates via indirect dispatch; draw rescued. Avoids popping while recovering false occlusions.
   - Relevant idea: treat "HZB rejected" as candidate set, not final reject; same safety direction as our reorder-not-drop rule but with explicit rescue draw.
   - https://github.com/whlee503/ue5-gpu-driven-culling

3. **zeux/niagara** / meshlet cluster pipelines (reference pattern)
   - Two-phase occlusion (previous frame depth pyramid), task/mesh shader or compute-driven cluster culling, persistent GPU scene buffers, async streaming residency, feedback for visible clusters.
   - For this codebase (instance/tile granularity): nearest next steps are (a) explicit 2-phase HZB candidate-rescue, (b) cost-weighted budget (instances*tris/proxy cost), (c) hard residency tiers with strict evictable offscreen pool.

## Recommended next steps (ponytail)
1. Make maxActive meaningful: separate "on-screen protected" from "evictable over cap" with a hard cap mode (or distance/priority-based eviction score).
2. Add cost-weighted budget (`triangles/pixels estimate`) instead of raw instance count.
3. Add 2-phase occlusion scheduling for Hi-Z-rejected tiles: keep as candidates for rescue pass when new depth built.
4. Add per-tile residency state for VRAM chunks (resident/loading/evicted) to make VRAM reclaim real.
