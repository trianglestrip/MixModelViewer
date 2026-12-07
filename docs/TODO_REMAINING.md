# TODO / Remaining (recorded 2026-12-07, updated 2026-12-08)

Baseline: `python tools/run_gates.py` = 7/7 PASS, frame-hash `0xbd2e4a53a1eed5a6` (stress_310k, offscreen-default path).

## Done (verified slices)
- Non-scheduling 2026-12-08: per-instance attribute gather (`gather.comp.glsl`
  + `gatherVao`/`gatherEdgeVao`, divisor=1). 1M full 55.9 -> 60.3 fps, p95
  50.2 -> 18.1 ms, 32.5M tris; gates 7/7, hash unchanged. VRAM +52 B/instance.
- Scheduling 2026-12-08: sustained active-set cost cap (`--cost-cap`, default on;
  `--no-cost-cap` fallback; `--all-tiles` reference disables it). 1M: 55.9 -> 60.2
  fps, p95 50.2 -> 17.5 ms; 745k/1.077M active at 60fps. Gates 7/7, hash unchanged.
- Merge 2026-12-08: rebase + stash WIP restored. Fixed `reset.comp.glsl` binding-11
  `EdgeCommands` aliasing the selection SSBO (isolate-test all-selected), and the
  initialize deferred-command zeroing that made the main draw an empty MDI once the
  chunked instance pool owned residency. Gates 7/7, frame-hash
  `0xbd2e4a53a1eed5a6`; new-format `--edges` 60.2 fps validate PASS (`BENCHMARK §47`).
- (2) Large-mesh split: `--split-tris <n>` (default 0). No-split hash matches baseline; split `--validate --all-tiles` PASS.
- (4) Selection: Shift+LMB box select (projected AABB center) + name/node_path substring selection (HUD/CLI `--select-name`/`--select-name-test`) + expandable hierarchy tree UI (node_path-backed). `select-name-test` PASS (hits=358800 on pipe_named).
- (1) Per-face material (partial): converter splits multi-material meshes by `face_material` and assigns per-piece material color to instances. Single-material path unchanged (hash unchanged).
- (3) Out-of-core/predictive IO (partial): mmap + working-set eviction/maxActive + Win32 `PrefetchVirtualMemory` for upcoming tile instance ranges; `--vram-budget-mb` tracks GL buffer bytes and applies reclaim policy (disable HiZ/SSAO, cap maxActive) when over budget.

- (Sched-1) maxActive meaningfulness (partial): over-cap now evicts off-frustum tiles immediately (grace 0) with larger batch; `--hard-max-active`. On-screen tiles still protected, so active can exceed cap in all-on-screen orbit (no-pop by design).
- (Sched-2) Cost-weighted budget (done, minimal): per-tile triangle-equivalent cost; `--cost-budget` switches budget consumption from instances to cost.
- (Sched-3) 2-phase HZB candidate rescue (partial, scheduler-level): masked-out tiles are deferred candidates and naturally rescued when refreshed mask marks them visible (pass-1 rescan). Not a full GPU two-pass HZB rejected-candidate redraw.
- (Sched-4) Residency state machine (partial): per-tile Unloaded/Prefetched/Resident/Evictable states + telemetry; over-budget now actually releases optional GPU targets (HiZ/SSAO RT) via pipeline.releaseOptionalGpuResources(). No real geometry/chunk alloc/free/rebuild (monolithic SSBOs).
- (Arch-1) Unified RenderTargets/FBO (partial): `RenderTargets` + ensure/destroy + offscreen sceneFBO blit now default-on; MRT/frame-hash path unified. Default/offscreen frame-hash baseline unified to `0xbd2e4a53a1eed5a6`.
- (Arch-2) Depth prepass (done, optional): `--depth-prepass` uses same MDI/cull, depth then LEQUAL shade; hash/validate PASS.
- (Arch-3) MRT normal/velocity (wired): offscreen MRT (`--mrt`) binds 3 draw buffers and shader outputs normal+velocity; prevViewProj uniform wired. SSAO consumes MRT normal when available (`uUseNormalTex`, fallback depth-gradient). `--mrt --ssao` validate PASS. TAA consumer wired (`--taa`, history ping-pong + velocity reprojection); default off, gates unchanged.

## Remaining

- Tried 2026-12-08 (non-scheduling): per-instance Hi-Z in `cull.comp.glsl`
  using the transformed oriented AABB. pipe_network_1m full run: visible
  903,868 unchanged; default cost cap +1.7% (745k -> 758k active). Thin pipes'
  screen rect includes background, so the max-depth fetch saturates at 1.0 and
  the test rarely culls; reverted. Next: vertex throughput (per-instance
  attribute gather), texture/material, residency.

### (0) 1M full scene at 60fps (RESOLVED 2026-12-08, gather)
Per-instance attribute gather: 1M full = 60.3 fps, 1.0776M active, 32.5M tris,
p95 18.1 ms; default cost cap reaches total and remains as a safety net for
over-budget scenes. No LOD (user decision). VRAM cost +52 B/instance
(gl-buffer 66.1 -> 119.6 MB). Next non-scheduling work: texture/material
pipeline, geometry chunk LRU/VRAM budget, selection completeness; optional
instance-attribute compression (q -> mat3) for more vertex headroom.

### (1) End-to-end texture pipeline (NOT DONE)
Current gap: no UVs, no texture/material sections, no texture decode/upload, no shader sampling.
Needed (backward-compatible, prefer v3 optional sections):
- Format: new optional sections for UVs (per-vertex), material table (baseColor/textureId), texture descriptors, embedded RGBA pixels (or external path reference).
- Converter: export UVs; read material diffuse texture; pack/embed; set materialId/textureId; include material/texture in dedup key.
- Loader: map new sections when present; keep old files working.
- GPU: UV buffer + vertex attribute; texture array/atlas upload; bindless or bound sampler set.
- Shader: sample baseColor texture when present, fallback to instance color.
- Validation: needs a textured FBX/asset (none of current stress/pipe assets have textures). Decision needed: embed RGBA vs external path; provide or generate a test textured asset.

### (3) Real VRAM tile/geometry residency + reclaim (PARTIAL)
Done (verified): instance SSBO virtualized into fixed-size chunks (65536 instances) with page-table SSBO + resident pool; LRU eviction/reload under cap. Frame-pinned chunks prevent thrash (no evict of chunks needed this frame).
Bindless buffer (NV_shader_buffer_load) now active for instance/page-table access: raw GPU-address pointers (`uInstancePtr/uPageTablePtr`) + `glUniformui64NV`; buffers resident via `glMakeBufferResidentNV` (addresses logged). SSBO binding kept as fallback declaration.
Geometry residency (coarse whole-buffer slice): VBO/EBO/edgeEBO/VAOs can be evicted and reloaded on demand (`ensureGeometryResident`), with `--geom-residency-test` PASS. VRAM breakdown prints fixed+geom+instPool.
Evidence:
- stress_310k cap 2/5: resident=2 poolMB=6.00 loads=1140 evictions=1138 PASS
- pipe_network_1m cap 10/17 (motion-test): resident=10 poolMB=30.00 loads=66 evictions=56, 60.3fps PASS
- stress_310k sufficient cap 5/5 + --validate: cull-outputs PASS, hide-instance PASS, loads=0 evictions=0
- bindless-buffer validate: cull-outputs PASS visible=299728, hide-instance PASS expected 299727
- geom-residency-test (stress_310k): bytes=528 loads=2 evictions=1 resident=1 PASS
- gates 7/7 PASS (frame-hash 0xbd2e4a53a1eed5a6)
Missing-chunk fallback: shader skips (cull continue / draw clip).
Remaining:
- Geometry/index VBO+EBO residency is coarse (whole-buffer evict/reload), not per-geometry/per-chunk; no budget-driven geometry LRU (risk of thrash with MDI). 
- VRAM budget auto-sizes instance pool slots (`--vram-budget-mb` / `--vram-budget-auto` via NVX 60% available) with LRU eviction/reload; instance-only (not geometry).
- Predictive load still mmap-range prefetch only; per-frame chunk upload budget exists (`--chunk-load-budget`), PBO staging + glCopyBufferSubData + non-blocking glFenceSync completion tracking added (uploads/uploadMB/fenceDone/pending stats). Still no double-PBO persistent-map background DMA queue / priority queue.
- Large-asset VRAM cap validation (512MB/1GB/2GB) and fine-grained geometry-chunk residency/rebuild.

### (4) Scene-graph subtree semantics (PARTIAL)
Current: node_path exported; name/path substring selection; expandable path-based tree UI; stable node-id SceneGraph index (DFS ids, parent/children/path/instanceIds) built from node_path; subtree select/hide/isolate by node id (`--scene-graph-test --select-node-test --node-ops-test` PASS on pipe_network_359k.fvm). HUD hierarchy tree now has per-node S/H/Iso/Sh (select/hide/isolate/show) actions.
Remaining (if "true scene graph" required): export explicit parent/child ids from source format, preserve richer hierarchy metadata beyond path strings, HUD shows path-tree (not numeric node-id labels yet).

## Notes
- No push. Changes are local/uncommitted.
- Do not break gates/hashes when adding format features (optional sections only).
