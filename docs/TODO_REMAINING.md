# TODO / Remaining (recorded 2026-12-07, updated 2026-12-08)

Baseline (2026-12-15 measured): `python tools/run_gates.py` = **24/24 PASS** (2 further gates SKIP when `pipe_network_359k.fvm` / `build/verify/stress_tinytiles.fvm` are absent; fixture gates SKIP when the generated assets are absent); frame-hash `0x38b05ac9dc80f813` (stress_310k, offscreen `--all-tiles` path; TAA/SSAO/IBL default on, environment IBL default `studio`; instance-cap controller default). The `0x2f88a210eb70b5ab` baseline recorded in BENCHMARK §141 is superseded: §142 stopped the instance-cap controller from overriding `--all-tiles`, so the gate runs the full-activation path again (AGENTS rounds 135/136). Local GPU is an NVIDIA MX550 2 GB (matches the AGENTS.md §2 environment table; the RTX 2060 SUPER named in README / `bench/baseline_rtx2060s.json` is the upstream author's machine, so those fps tables are not reproducible here). Current model set / benchmark snapshot: BENCHMARK §95.

调度相关的现状与对照 Navisworks 见 `docs/SCHEDULING.md`（本文件仅保留条目式 TODO）。

## Open items (authoritative, 2026-12-12)

1. **纹理**：base-color + normal map（§112）；UV set 由纹理的 `uv_set` 选定（§100）；
   转换侧 BC1（§99）/BC7 mode 6（§104）；粗糙度/金属度贴图未读（尝试后回退：ufbx 只在特定 PBR
   材质模型上映射，现有资产/夹具是 Phong，§112）；无 ASTC（NVIDIA 桌面不暴露）。
2. **几何驻留**：chunk 粒度；单几何内部 submesh 分片**按设计不做**（§107：一个几何一条命令，
   分片只能部分绘制；用转换期 `--split-tris`/`--manifold-split` 拆分）。chunk 顶点跨度 3x 计费 bug 已修。
3. **场景图**：已存 parent/name/实例映射、源端 `sourceId`/类型/局部变换（§101/§106），
   HUD/CLI 直接消费持久化层级（§105）。
4. **预测性 IO / out-of-core**：整文件 mmap + Win32 预取；gather/slot 已按 active-set 上限
   逐几何裁剪（§119，stress_10m gl-buffer 1030.8→756.1 MB）；轨道预测预取未做。
5. **透明**：整块远到近排序（≤4096 共享内存；超过用 chunk 排序 + Merge Path，§102，2 万条已校验）；
   可选 WBOIT（`--oit`，顺序无关但更慢，§114）；`--render-scale <f>` 可直接削减
   overdraw 成本（§115，代价是分辨率）；救援段未排序，但 `--hiz-rescue` 实测
   rescuedInstances=0（§105），当前无可排序内容。
6. **Present 尾部**：10M/1M 的 p95 由 pbuffer/窗口 present 主导（调度压不掉）。

已关闭（本轮）：S1_Combined 整模全览 60fps（§96 策略 B）；`--cap-rotate-test`
阈值标定并入门禁（阈值 10，门禁 11/11）。

Closed by constraint (2026-12-12, no code path available):

- **ASTC**：NVIDIA 桌面驱动不暴露 ASTC；BC1/BC7/zlib 已覆盖可用压缩路径。
- **Present tail**：窗口/`pbuffer` 的 swap 由平台同步，应用侧无法移除；
  调度已把可压缩部分压掉，剩余 p95/p99 记为环境上限。
- **单几何内部 submesh 驻留**：按设计不做（§107），转换期拆分是支持路径。

### Out-of-core assessment (2026-12-12)

What is already out-of-core: the whole FVM is mmap'd (OS paging); the instance
SSBO is a chunked pool with a page table and LRU (VRAM-budget capped); the
geometry VBO/EBO/UV is a chunked slab with LRU; texture layers have a per-layer
LRU; uploads are PBO/fenced.

What stays fully resident, measured on `stress_10m.fvm` (gl-buffer 1030.8 MB,
instance pool 459 MB, fixed 585.5 MB): the gather buffer (40 B/instance =
400 MB), the slot->geometry map (4 B = 40 MB), the selection mask (4 B = 40 MB)
and the command ring. Real BIM models are small in instance count
(S1_Combined: 140k instances -> ~6 MB of gather), so this only matters for
multi-million-instance stress models.

Sizing gather/slotToGeom to `maxActive` was assessed and NOT done: the compact
slot space is a static per-geometry layout (`geomOffset[g]` = prefix sum of each
geometry's capacity), so shrinking it requires a bounded allocation plus
clamping in cull, gather, the transparent sort and validate - and the soft
`maxActive` cap is not a hard bound (on-screen tiles are protected, so the
active set can exceed it). A wrong bound corrupts neighbouring geometries
silently. The only provably safe cap is `min(n_g, maxActive)` per geometry,
which helps only when one geometry holds more instances than the cap
(stress_10m), and needs the same clamping work. Decision: keep full capacity;
revisit only if multi-million-instance models become the target.

Predictive IO is mmap prefetch (`PrefetchVirtualMemory`) of the next tiles; a
velocity-based predictor was considered in earlier rounds and has no measured
headroom to recover (page faults on mapped data are cheap).


## Done (verified slices)
- Converter texture extraction 2026-12-11: `converter_texture.{h,cpp}` decodes
  images with WIC (embedded `Content` payloads and external files); `fbx2fvm`
  writes the texture table + pixels (entry 0 = none, content deduplicated) and
  materials key on (face color, textureId). Generated textured cube: external
  and embedded both `decoded=1`, viewer `[tex] active=1`, same color hash
  `0xffeaad7c4d30240e` vs `0x5ab37f564c09c17c` untextured. New gate
  `textured-convert (WIC)`; gates 8/8 before it, see the run log. Limits: only
  base-color/diffuse map, UV set 0, raw RGBA8 storage.
- TAA scheduler matrix 2026-12-11: the scheduler receives the un-jittered
  viewProj, so TAA no longer forces a tile re-sort every 2 frames
  (77.5k tiles: sched 0.041 ms, 2/35 frames sorted; TAA depth hash unchanged).
- Texture zlib compression 2026-12-11: the converter stores texture payloads
  compressed when smaller (format 1; viewer inflates at upload). 64x64
  checker: 16,384 -> 223 B, FVM 18,701 -> 2,540 B, identical color hash;
  `--no-texture-compress` A/B.
- Exact box selection 2026-12-11: `PickTarget::resize/readSubRegion`,
  `ViewerApp::pickRegion/selectBox` render the id buffer at full window size
  and read only the rectangle (the 1x1 skew loses precision when scaled).
  Center approximation remains only for rectangles above 512x512.
  `--box-select-test` verifies it headless; a 1x1 rect must agree with the
  point pick (verified on a convex asset; exact shared-edge pixels of a
  regular grid may round differently). stress: 500x300 rect -> 1790
  instances, full screen -> 16,194.
- Fog + section plane 2026-12-10: `--fog <start> <end>` / `--fog-color`
  blend the tone-mapped color by camera distance (depth hash unchanged,
  color hash changes); `--clip-axis x|y|z` / `--clip-value` / `--clip-invert`
  discard one side in the fragment stage and reject fully clipped instances
  in the cull pass (stress visible 299,728 -> 4,423 at x=0). HUD controls for
  both. `--validate` skips hide-instance while clipping is active (the victim
  may be clipped; cull-outputs still passes). Default off; gates 8/8.
- Per-instance transparency sort 2026-12-10: `transparent_sort.comp.glsl`
  sorts each transparent geometry's visible gather records far-to-near on the
  GPU (bitonic, 512-record shared-memory cap), writes them to a separate
  `transparentGatherSsbo` at `transparentOffset[g]`, and the copy shader
  rewrites the command's baseInstance to that block. `validateVisibleCounts`
  checks the order (S1: 248 geometries, 190 multi-instance, max 194) and the
  depth hash is unchanged (`0x10d1194714192e30`). S1 fps 47.2 vs 48.2 without
  the sort (noise); gates 8/8. Counts >512 copy unsorted; rescue segment stays
  unsorted.
- Manifold-first split 2026-12-10: `--manifold-split` (default off) splits
  a mesh into connected components by shared positions before the
  `--split-tris` octree. `--manifold-min-tris` (512) merges slivers into one
  remainder, `--manifold-max-pieces` (64) caps the large shells. Real S1:
  25,248 -> 25,625 geometries, 140,105 -> 155,009 instances, drawn/fps
  unchanged (already per-element). GNI city: drawn 482,089 -> 455,292
  (-5.6%), fps 2,408 -> 2,454. Synthetic city block: drawn -11.2% but fps
  -9.6% (0.4 ms frames are overhead-bound). Pieces share the node transform,
  so tile AABBs are unchanged; only per-instance frustum culling benefits.
  Validate PASS on all three; flag off is byte-identical.
- Correctness batch 2026-12-10: `validateVisibleCounts` now checks the edge,
  proxy, rescue and transparent command segments in addition to the triangle
  segment. This exposed an off-by-one in `commandCount()` (3G+2 vs the 3G+1
  allocated): the oversized readback failed with GL_INVALID_OPERATION and
  zeroed the validation data. Fixed. The HUD Hierarchy cache keys on model path
  + instance count; CLI unknown flags / missing values print
  `[cli] unknown option or missing value`; `--orbit-pitch` is clamped to the
  camera's +/-89 deg limit. S1 same-caliber A/B: default cap 59.5 fps
  (108,361/140,105) vs --all-tiles 47.5 fps (140,105); Hi-Z culls 0 tiles on
  S1, so it is vertex-throughput bound. 4x4x4 proxies measured identical
  drawn tris/fps, reverted. Bindless Hi-Z/SSAO/depth textures are now made
  non-resident before deletion (buffers were already handled). Verified:
  gates 8/8, frame-hash unchanged.
- Geometry names 2026-12-10: the writer packs `GeometryBuild.name` into the
  property string pool and fills `GeometryEntry.nameOffset/nameLength`; old
  files keep 0/0 and read an empty name. `fvm_sanity.py` prints the non-empty
  count and samples. occlusion_walls reconvert => `1/1 ['Cube']`; old
  stress_310k => `0/1`; gates 8/8, frame-hash unchanged.
- Scheduling 2026-12-10: cost-cap walk skips (not stops) tiles that do not
  fit, so the cap fills the remaining budget; the shrink decision uses the
  p90 of the newest 4 GPU samples instead of the 8-sample median. A/B on
  stress_310k/hitos/city shows no systematic regression; gates 14/14,
  frame-hash unchanged (`BENCHMARK §70`).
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
- [x] TAA determinism + fixed-frame benchmarks (2026-12-08): `--benchmark-frames <n>` runs an exact frame count so history-based passes are reproducible. New gate `taa-fixed-frames` requires the TAA depth hash to match across two runs (current `0xb30498aa1713d8fe`; it differs from the non-TAA hash by design because TAA renders through MRT/offscreen targets). The gate checks cross-run consistency, not the absolute value; the constant here is a reference for drift detection only.
- [x] TAA color-history determinism (2026-12-08): on the small fixture (one instance) the TAA COLOR hash reproduces exactly across runs (`0x03aac0b7b5a505b8`), now gated by `taa-color-fixed-frames`. On stress_310k the color hash still varies with a fixed frame count even after 8 warm-up frames (experiment reverted): the cull's `atomicAdd` ordering changes the compact-list order between runs, so equal-depth pixels can be shaded in a different order. Depth stays deterministic, so only depth is gated on large assets.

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

### (1) End-to-end texture pipeline (DONE 2026-12-11: converter extraction via WIC)
- [x] Format/loader first step (2026-12-08): optional sections `kSectionUvRanges=18` / `kSectionUvs=19` / `kSectionMaterialTable=20`; `GeometryView` gains `uvs/uvCount/materialId` (material id stored in `GeometryEntry.pad0`); `Model` accessors `hasUvs/uvRanges/uvData/materialData/materialCount`; writer support via `GeometryBuild.uvs/materialId` and `ModelBuild.materials`. Old files load unchanged (sections absent) and the converter does not write them yet, so gates and frame-hash are unaffected. Round-trip verified with a standalone temp test (write -> open -> check UV range/value, material table, per-geometry material id, geometry without UVs) - all checks PASS.

- [x] Converter writes UVs/materials (2026-12-08): `GeometryBuild.uvs` is filled from ufbx `vertex_uv` per corner (swapped with the winding flip, carried through material/spatial splits, copied in `quantizeMesh`); `ModelBuild.materials` gets one record per distinct face color with `GeometryBuild.materialId` referencing it (entry 0 = default). The geometry dedup hash/equality now include UVs so UV seams cannot be merged. Evidence: `ferrari.fbx` reconverts with `[fbx2fvm] materials: 16 (from face colors)`, 51 geometries; `ferrari.fvm` (24.1 MB) loads offscreen in `fvm_viewer` and renders (`[verify] depth-hash=0xb1ed120349194786`), and offscreen gates stay 7/7 with `stress_310k` frame-hash `0xbd2e4a53a1eed5a6` unchanged.

- [x] Renderer consumes the material table (2026-12-08): the table is uploaded as an SSBO (vertex binding 14, always bound with a default entry), `GeometryRecord.padding` now carries `materialId`, and `instance.vert.glsl` uses `materials[id].baseColor` (sRGB -> linear) when `id > 0`, otherwise the instance color. Evidence: `ferrari.fvm` renders offscreen with unchanged depth hash `0xb1ed120349194786`; offscreen gates 7/7 with `stress_310k` frame-hash `0xbd2e4a53a1eed5a6` unchanged.

- [x] Texture section + sampling (2026-12-08): optional `kSectionTextureTable=21` (`TextureRecord`: width/height/dataOffset/dataBytes/format) + `kSectionTextureData=22` (embedded RGBA8); `Model` accessors `textureData/textureCount/texturePixels/hasTextures`; writer support via `ModelBuild.textures/textureData`. GPU: per-vertex UV VBO (attribute 9), `GL_TEXTURE_2D_ARRAY` built from the section, fragment shader samples `uTextures` with the stored UVs when the material has `textureId != 0` (sRGB decoded), else falls back to material/instance color. Test asset: 2x2 RGBA checker written by a standalone temp test; `fvm_viewer` renders it offscreen (`depth-hash=0x05866121d98f48aa`, min depth 0.9785 = geometry visible). The chunked geometry slab path disables texture sampling (baseVertex remap would break the UV indexing).

- [x] sRGB + mipmaps + regression (2026-12-08): the texture array uses `GL_SRGB8_ALPHA8` (hardware linearization; the shader no longer decodes manually), a generated mip chain and `GL_LINEAR_MIPMAP_LINEAR` minification. `tools/run_gates.py` adds `textured-triangle`: loads the fixture (`assets/output/textured_triangle.fvm`, UV + material + embedded 2x2 RGBA texture) and requires `drawn > 0`, SKIP when absent. Evidence: offscreen gates 8/8 PASS, `textured-triangle textured_triangle.fvm: PASS (drawn=1)`, stress frame-hash unchanged.

- [x] UV slab residency (2026-12-08): the geometry slab now allocates a UV slot region (2 floats per vertex, same slot layout as positions) and uploads each chunk's UV range when the chunk loads, so texture sampling is no longer disabled under chunked geometry residency. Evidence: `textured_triangle --geom-slab-slots 2` reports `[tex] materialEntries=2 textureEntries=2 active=1` and `drawn=1` (previously texture sampling was forced off when chunked); tight-budget `ferrari_split_tiny` residency still passes (`slabMB=11.36`, `loads=16 evictions=4`).

- [x] Per-texture UV transform (2026-12-08): `MaterialRecord` gained `uvOffset/uvScale` (48 B, identity defaults); `instance.vert.glsl` computes `vUv = aUv * uvScale + uvOffset` before sampling. The textured fixture was regenerated with a non-identity transform (offset 0.25, scale 0.5), its round-trip check passes, and the viewer loads it offscreen (`[tex] active=1`, `drawn=1`).
- [x] Texture layer indexing fix (2026-12-08): the fragment shader sampled layer `textureId - 1`, but entry 0 is the "no texture" dummy whose storage is undefined - a material with `textureId = 1` sampled the dummy layer, so color hashes were unstable. Layer is now `textureId` (entry 0 is never sampled). Corrected A/B with the fixed indexing (same depth-hash `0x05866121d98f48aa`): UV transform `0x2a2ebc87d838334a` vs identity `0x4fba923a2124c71c` - the transform genuinely changes the sampled color.

- [x] Color-hash readback (2026-12-08): `--frame-hash` now also prints `[verify] color-hash=...` (RGBA8 readback), because the depth hash cannot see shading/sampling changes. A/B on the textured fixture with the per-texture UV transform vs identity: identical depth-hash `0x05866121d98f48aa`, different color-hash (`0x6ceef837cfa44e51` vs `0x81cb81fbf1e21499`) - proving the texture is actually sampled and the transform changes the rendered color.

- [x] Optional zlib texture compression (2026-12-08): `TextureRecord.format` 1 = zlib-compressed RGBA8 (`dataBytes` = compressed size), inflated at GPU upload with zlib (linked from the vcpkg OSG root). Format 0 (raw RGBA8) stays the default and old files are unchanged. Evidence: the textured fixture patched to format=1 renders with the identical color-hash `0x6ceef837cfa44e51`; a `textured-triangle-zlib` gate compares the two color hashes.

- [x] Texture array in the VRAM budget (2026-12-08): `UploadedBuffers::textureBytes` is counted in `glBufferBytes` (and shown as `tex=` in the `[vram]` line), and `releaseOptionalGpuResources` deletes the texture array when over budget - sampling then falls back to flat material/instance colors. Evidence (1024x1024 fixture): `--vram-budget-mb 1` => `[vram] buffers=8.0 MB (... tex=8.00MB)`, "over budget ... released optional GPU targets", `[tex] ... active=0`, still drawn; `--vram-budget-mb 512` => `[tex] ... active=1`.

- [x] Per-layer texture residency with LRU (2026-12-08): `texturePageSsbo` maps texture entry -> resident layer (`0xFFFFFFFF` = evicted); `ensureTexturesResident` touches material-referenced entries every frame and loads missing ones into free or least-recently-used layers; `setTexturePoolSlots(g, n)` recreates the array with n layers and the VRAM over-budget path now shrinks to 1 layer instead of deleting the whole array. Evidence on the 1024x1024 fixture: `--vram-budget-mb 1` => `[tex] ... active=1 layers=1/2` (previously `active=0` because the array was dropped); `--vram-budget-mb 512` => `layers=2/2`.

- [x] Tile-priority texture LRU (2026-12-08): the active-tile list (already sorted by scheduler priority) touches texture entries from the least to the most important tile (bounded scan, 65k instances), so the highest-priority textures are the most recently used; missing entries load highest-priority first and the material-order touch remains only as a fallback when no tile touched anything. `[tex]` now prints the resident entry ids. Evidence: 1-layer pool on the big fixture => `[tex] ... layers=1/2 resident=[1,]` (the referenced entry stays, the dummy is evicted).

- [x] BC1/S3TC compressed textures (2026-12-08): `TextureRecord.format` 2 = BC1 sRGB blocks; when every non-empty entry is BC1 the array storage is `GL_COMPRESSED_SRGB_ALPHA_S3TC_DXT1_EXT` and layers upload via `glCompressedTexSubImage3D` (pool reload path included). Solid-color fixture: BC1 color-hash `0x88932e0ba7daa442` equals the RGBA8 baseline. A red/green checker differs only because BC1 mip averaging is lossy (documented, not a decode bug). The gates add `textured-triangle-bc1`.

- [x] BC7/BPTC loader support (2026-12-08): `TextureRecord.format` 3 = BC7 sRGB blocks (16 B per 4x4); a homogeneous BC7 set allocates `GL_COMPRESSED_SRGB_ALPHA_BPTC_UNORM` storage and uploads through `glCompressedTexSubImage3D` (pool reload path included). The fixture was encoded with bc7enc (fetched from GitHub and built in a standalone temp test); the `textured-triangle-bc7` gate requires the texture path active and geometry drawn. BC7 is lossy, so its color hash (`0xcf80bd1884bf86b5`, deterministic across runs) legitimately differs from the RGBA8 baseline (`0x88932e0ba7daa442`) - unlike the BC1/zlib solid-color cases, which match exactly.

- [x] Mixed-format texture arrays (2026-12-08): two `GL_TEXTURE_2D_ARRAY` pools per file (pool 0 = RGBA8, pool 1 = compressed BC1/BC7), each with its own page table (bindings 15/16) and sampler (units 4/5). `MaterialRecord.flags` bit 0 records the pool at upload time and the vertex stage forwards it to the fragment stage. Fixture: one RGBA8 red texture + one BC1 green texture vs the all-RGBA8 reference => identical color hash `0x88932e0ba7daa442` (`[tex] layers=[1/1,1/1]` vs `[2/2,0/0]`); gate `textured-mixed-arrays`.

- [x] Converter texture extraction (2026-12-11): `converter_texture.{h,cpp}`
  decodes images with Windows WIC - embedded `ufbx_texture.content` payloads
  (memory stream) and external files (resolved relative to the FBX). `fbx2fvm`
  loads embedded content, reads each material's base-color/diffuse texture,
  writes the texture table + RGBA8 pixels (entry 0 = none, content
  deduplicated) and keys materials on (face color, textureId).
  `tools/gen_textured_fbx.py` generates a textured cube (external PNG or
  embedded base64); both convert `decoded=1` and render `[tex] active=1` with
  the same color hash `0xffeaad7c4d30240e` (untextured `0x5ab37f564c09c17c`).
  Gate `textured-convert (WIC)`; gates 9/9 (`BENCHMARK §80`).

Current gap: no ASTC (NVIDIA desktop hardware does not expose it).
Remaining texture limits (not blocking):
- only the base-color/diffuse map is read (normal/roughness maps unused);
- UV set 0 only (ufbx `uv_set` not honored);
- textures stored as raw RGBA8 at conversion (BC1/BC7 encode is viewer-side).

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
- [x] Budget-driven geometry residency fix (2026-12-08): the one-shot whole-buffer eviction used to run even when evicting geometry could not bring the footprint under budget, which set `geomBudgetEvicted` and permanently disabled rendering (black frame). It now only evicts when `used - geomBytes <= budget`. Verified on stress_multigeom with `--vram-budget-mb 5` (over budget: 7.1 MB): before => `geom-residency-test FAIL`, `validate hide-instance FAIL visible=0`; after => `geom-residency-test PASS`, `validate cull-outputs PASS visible=62020`, `hide-instance PASS`. With `--vram-budget-mb 40` (fits): slab not needed (`chunks=0/0`), test PASS, validate PASS. Chunk-level slab LRU already evicts least-recently-used chunks when `--geom-slab-slots` caps them.
- [x] Budget-driven auto slab (2026-12-08): with `--vram-budget-mb`, if geometry can be split into more than one chunk the viewer now always initializes the chunked slab LRU instead of the one-shot whole-buffer eviction; the one-shot path remains only for single-chunk geometry. Evidence (offscreen, stress_multigeom, budget 5 MB): `[vram] auto geom-slab (LRU): chunks=8 slots=8 budgetGeom=0.91MB`, `geom-residency-test PASS` (`loads=17 evictions=1 residentChunks=8`), and `--validate --all-tiles` => cull-outputs/hide-instance PASS.
- [x] Real LRU eviction validation (2026-12-08): generated `ferrari_split_tiny.fvm` from `ferrari.fbx` (`--split-tris 50000 --tile-size 8`) => 65 geometry chunks, 9 tiles. With `--vram-budget-mb 12 --geom-slab-chunk-geoms 1` (offscreen, motion) the slab is capped: `chunks=65 slots=6 slabMB=11.36` (fits the 12 MB budget), `[geom-residency] loads=16 evictions=4 residentChunks=6`, `geom-residency-test PASS`. Reference mode `--validate --all-tiles` raises to `slots=65` and passes cull-outputs/hide-instance.
- [x] Slot-size fix (2026-12-08): the auto-slab slot count divided the geometry budget by the AVERAGE chunk size, but a slot is sized to the LARGEST chunk - with ferrari_split it allocated 53 x ~1.9 MB = 100 MB at a 12 MB budget. It now divides by `Pipeline::geometrySlabSlotBytes()` (max chunk) after configuring the chunk table, yielding 6 slots / 11.36 MB.
- [x] Regression gate (2026-12-08): `tools/run_gates.py` adds `geom-slab-lru ferrari_split_tiny.fvm` (`--vram-budget-mb 12 --geom-slab-chunk-geoms 1 --geom-residency-test`): requires `[geom-slab] slots < chunks` and the test PASS; SKIPs when the generated asset is absent. Gate output is matched from stdout+stderr because `[geom-slab]` is written to stderr.
- Geometry/index VBO+EBO residency is coarse (whole-buffer evict/reload) when the slab is not enabled; no per-geometry rebuild yet (risk of thrash with MDI). 
- VRAM budget auto-sizes instance pool slots (`--vram-budget-mb` / `--vram-budget-auto` via NVX 60% available) with LRU eviction/reload; instance-only (not geometry).
- Predictive load still mmap-range prefetch only; per-frame chunk upload budget exists (`--chunk-load-budget`), PBO staging + glCopyBufferSubData + non-blocking glFenceSync completion tracking added (uploads/uploadMB/fenceDone/pending stats).
- [x] Upload queue priority verification (2026-12-08): instance chunk loads follow the scheduler-priority-sorted active tile list (cross-module priority) and the shared BudgetController IO quota; `[inst-residency]` now prints `residentChunks=[...]`. Evidence: `--instance-pool-slots 1` keeps chunk `[2]` resident, not the lowest id `0`, so loading follows priority rather than chunk order; `pending=1/queued=1` shows the quota deferral; with `slots=5` everything is resident with no uploads. Both `[inst-residency-test] PASS`.
- [x] Deferred cross-frame GL copy (2026-12-08, `--defer-upload`, default off): a chunk is staged into a persistent PBO in one call and the PBO -> instance SSBO copy is issued by the next call once its fence signals (one fence per PBO slot, protecting slot reuse). Verified on stress_310k with `--instance-pool-slots 2`: identical residency to the sync path (`residentChunks=[2,3]`, `uploads=2`) and `[inst-residency-test] PASS` in both modes; `frameUploadMs=0.000` in both, so there is no measurable gain - the CPU staging it overlaps is already negligible. Kept opt-in, not enabled by default.
- Background DMA queue (worker thread + double-PBO persistent map): ATTEMPTED AND REVERTED 2026-12-08. An opt-in worker staged the next instance chunk into a double-buffered heap area (the existing PBO/fence path untouched, GL staying on the main thread), but the staged data was never consumed: `staged=0` in both the 1-slot and 2-slot `--inst-residency-test` runs (both PASS). Chunk uploads are consumed immediately within the same call, so the worker has no overlap window, and `frameUploadMs=0.000` already shows staging is negligible. Real overlap needs a deferred cross-frame GL copy design; the experiment was reverted to keep the tree free of dead complexity.
- [x] Large-budget VRAM cap validation (2026-12-08): `ferrari_split.fvm` (14.6 MB buffers, 15.2 MB geometry) with `--vram-budget-mb 512/1024/2048 --geom-residency-test` (offscreen): all three PASS; the footprint fits so the slab is not needed (`chunks=0/0`) and whole-buffer residency is used. Fine-grained geometry-chunk residency/rebuild is covered by the slab tests above.
- [x] Large real-asset VRAM cap validation (2026-12-12): S1_Combined (315 MB file, 199.2 MB
  GL buffers, 25,248 geometries) and GNI_Model6_Complex (221 MB file, 128.2 MB buffers) with
  `--vram-budget-mb 512/1024/2048 --geom-residency-test` (offscreen): all PASS, whole-buffer
  residency (`chunks=0/0`), 48.3 fps / 337 fps at `--all-tiles`. The earlier "no large asset
  available" blocker is resolved by these assets.
- [x] Auto-slab budget accounting + thrash guard (2026-12-12): `geometrySlabSlotBytes()` now
  includes the UV slot region (2 floats/vertex); on S1 at 128 MB the old count was 31 slots
  x 5.9 MB = 181.8 MB against a 106.2 MB geometry budget, now 18 slots. The budget path also
  skips the slab when it cannot hold at least a quarter of one tile's chunk set
  (`geometryMaxChunksPerTile()`), and in `--validate` (reference mode), because one slot per
  chunk pads every chunk to max size (25k x 5.9 MB). When skipped, geometry is kept full-size
  and reported over budget instead of evicting it into the `geomBudgetEvicted` black frame.
  Evidence: S1 at 128 MB measured 6.7 fps / 150 ms frames before, 47.5 fps after
  (`[vram] auto geom-slab skipped: slots=18 per-tile chunks=644 (would thrash)`), and
  `--validate --all-tiles` at the same budget now passes cull-outputs (140,105) and
  hide-instance (140,104). Explicit `--geom-slab-slots 2` on pipe_network_1m still passes
  `geom-residency-test` (loads=5, evictions=1).
- Remaining: an instance-pool cap can still be skipped when the budget is below fixed + pool
  bytes (logged, no error); geometry residency stays chunk-granular (no intra-geometry
  submesh split).

### (4) Scene-graph subtree semantics (PARTIAL)
Current: node_path exported; name/path substring selection; expandable path-based tree UI; stable node-id SceneGraph index (DFS ids, parent/children/path/instanceIds) built from node_path; subtree select/hide/isolate by node id (`--scene-graph-test --select-node-test --node-ops-test` PASS on pipe_network_359k.fvm). HUD hierarchy tree now has per-node S/H/Iso/Sh (select/hide/isolate/show) actions.
- [x] Explicit hierarchy export (2026-12-08): the converter walks the ufbx parent pointers once and stores the chain as the `node_chain` property (unit-separator joined, unambiguous for node names containing '/'); the FVM scene-node section builds parent ids from that chain (older files fall back to splitting `node_path`). Evidence: `ferrari.fvm` reconverted and `--scene-graph-test --select-node-test` offscreen => `[scene-graph] nodes=58 root=0 instances=51`, `selected-node=1 name='main' subtree-instances=20`, `[select-node-test] node=1 hits=20 PASS` (58 nodes matches the source FBX node count).
- [x] HUD path-tree (2026-12-08): the SceneGraph panel now recurses through children (`TreeNode`) and labels each node with its path instead of a flat numeric-id list. Windowed-only UI, so it is verified by the Release build and unchanged offscreen gates.
Remaining (if "true scene graph" required): preserve richer hierarchy metadata beyond strings.

### Scheduling gaps vs Navisworks (analysis)
Derived from `docs/SCHEDULING.md` “对齐 Navisworks：劣势/差距”。用于排期（非承诺顺序）：

- [x] **优先级模型细化（P/A/D 语义）**（2026-12-08，小步）：
  - A：投影角 `cw<=1e-5` 时用 `1e-5` 钳制参与面积估计（不再对“部分 behind”一律给 2e9）；像素坐标钳制到 1.2x 视口后计算面积，抑制远离视口的爆炸值（`src/gpu/pipeline.cpp` 重排段）。
  - D/tie-break：角尺寸比较改为平方形式（免 sqrt），角尺寸相等时“更近者优先”。
  - 证据：gates 5/5 PASS、frame-hash 不变（`0xbd2e4a53a1eed5a6`）；stress_310k / stress_multigeom motion 基准前后对比（单次运行，本机噪声大）：310k 56.6→55.6 fps（p95 17.25→17.09）、multigeom 57.0→55.3 fps（p99 32.16→26.87），无系统性退化，需多次采样才可判定收益。
  - “重要性/语义权重”钩子：**暂缓**——当前无材质/纹理/业务语义数据源，无权重可乘时加 API 只是死代码；待纹理/材质管线提供语义后再评估。
- [x] **遮挡：从 reorder 提示走向可选硬策略**（已实现，结论：当前无实际收益，保留为可选能力）：
  - [x] 救援策略：`ProgressiveScheduler::setOcclusionRescueFrames(n)` + `--occlusion-rescue <n>`（默认 0=关）。mask==0 且未激活的 tile 连续 n 次 update 被延后后提升到可见优先 pass，防止过期 mask 饥饿（Hi-Z 在相机运动时本就跳过）。
  - [x] 构建/门禁：Release 编译通过；gates 5/5 PASS，frame-hash 不变（默认救援关闭）。
  - [x] **收益验证（2026-12-08）**：用 `--tile-size 8` 重新生成密集遮挡资产 `occlusion_walls_tinytiles.fvm`（768 tiles，原 proxy 只有 6 个），并用 `--budget 8` 拉长激活过程后 A/B（motion 4s）：
    - rescue 关：`occlusion-deferred=106`、active 5296、56.6 fps；
    - rescue 60：`occlusion-deferred=106`、active 5296、56.8 fps（4s 内不足 60 次 update 的 tile 未被提升）；
    - rescue 10：`occlusion-deferred=0`、active 5304、57.5 fps。
    - 结论：救援机制确实能清空延后积压（106 → 0），但收益受预算限制（active 仅 +8），帧率差异在噪声内；默认仍为关闭（0）。
  - [x] 完整“候选集 + GPU 救援重绘”（已实现，默认关闭）：设计见 `docs/SCHEDULING.md §9`。**路线已定并落地**：救援 cull 追加到 compact list（救援计数先由 pass 1 计数复制），随后重跑 gather；救援命令 `baseInstance=geomOffset[g]+pass1Count`，第二次 MDI 只画救援段。
    - [x] 布局第一��：命令段 `[2G+1..3G+1)` 救援三角形 + 计数段 `[G..2G)`；reset 自动清零、`patchCmdBuf` 同步 slab 重映射。gates 6/6、frame-hash `0xbd2e4a53a1eed5a6` 不变。
    - [x] 候选列表机制已在 768-tile 资产验证：`rejectedDispatchCap(gpuCountInSsbo)=768`、validate PASS（stress_310k: 303）。
    - [x] 着色器泛化：`cull.comp.glsl` 新增 `uCommandBase/uCountBase/uRescuePass`（默认 0 等于 pass 1 行为）；救援模式把 `baseInstance` 指向 pass 1 之后的追加区间，`atomicMax` 只统计救援实例。gates 6/6、frame-hash 不变。
    - [x] gather 泛化：`gather.comp.glsl` 新增 `uRescueCountBase`（默认 `0xFFFFFFFF` 关闭）；救援后重跑 gather 时传入 G，使追加的 compact-list slot 也能被 gather。`Pipeline::gatherVisible` 已接线。gates 6/6、frame-hash 不变。
    - [x] 救援 cull + 计数复制 + gather 重跑 + 第二次 MDI（2026-12-08）：`render()` 在 pass 1 绘制后重建 HZB、复制 `counts[0..G)` 到救援段、对候选列表跑救援 cull（`uRescuePass`）、重跑 gather 并只对救援三角形段发第二次 MDI；`--hiz-rescue` 门控，默认关闭；`updateHiZ` 通过 `_hizFreshForFrame` 避免重复重建。
    - 验证：`occlusion_walls_tinytiles`（768 tiles）`[hiz-rescue] candidates=128 rescuedInstances=0`；`--validate --all-tiles --hiz-rescue` 下 cull-outputs/hide-instance PASS（candidates=0）；救援关闭时 gates 6/6、frame-hash `0xbd2e4a53a1eed5a6`。
    - 发现：候选列表非空但救援实例为 0。原因是 pass 1 的 HZB 与当前视点一致且测试保守（被拒 tile 确实被遮挡），重建金字塔后仍被拒；两遍救援在当前“保守 HZB + 眼位匹配”策略下没有实际收益，保留为可选能力，若将来采用更紧的遮挡测试再评估。
- [x] **驱逐与硬约束**（2026-12-08，可选硬模式）：
  - `--hard-max-active` 现在是**严格上限**：先按原逻辑驱逐屏外 tile；仍超标时按优先级序从尾部（最低优先级）驱逐屏内 tile（受控弹出），每次驱逐给 30 帧再激活冷却（`setEvictCooldownFrames`），避免逐帧 evict/activate 抖动。默认（不开 hard）行为不变。
  - `--all-tiles` 参考模式现在同时关闭 `maxActive`（含 VRAM/HUD 重新下发路径），否则 validate 的 hide-instance 会因目标实例未激活而误报。
  - 证据（stress_310k，`--max-active 100000`，4s motion）：软上限 active=310000（不变）；硬上限 active=99056（<=100000）、evictedTotal=207、56.2 fps（软 56.5），drawn tris 3.61M -> 1.14M；`--validate --all-tiles --hard-max-active --max-active 100000` => cull-outputs PASS、hide-instance PASS；gates 5/5、frame-hash 不变。
  - 剩余：弹出仍可能被用户看到（低优先级屏内 tile），可继续做 LOD/距离协同的驱逐评分与专门的一致性回归脚本（validate 已覆盖 cull 输出）。
- [x] **成本模型**（2026-12-08，第一步）：静态三角形等效保留为 `_tileBaseCost`；`--cost-budget` 下每次重排加屏幕覆盖项 `alpha * projectedArea`（`alpha = sum(base)/sum(area)` 自校准）。激活时记录 `_tileActivatedCost`，驱逐按记录值扣减，重排改权重不会破坏 `_activeCost`。默认（不开 cost-budget）行为与哈希不变：gates 5/5、frame-hash `0xbd2e4a53a1eed5a6`。
  - 基准（单次运行，本机噪声大）：stress_310k `--cost-budget` 前 43.8 fps（p95 25.0）/ 后 52.0、52.8 fps（p95 19.3、19.8）；stress_multigeom 前 52.5 fps / 后两次异常低（环境噪声，GPU draw 47ms）后第三次 56.2 fps 正常。无稳定可证收益，也未观察回归。
  - [x] IO 成本项（2026-12-08）：`Pipeline::tileInstanceChunksResident(tile)` 暴露实例 chunk 驻留事实；`ProgressiveScheduler::setTileIoPending(mask)` 接收每 tile IO 待上传标记，激活时对未驻留 tile 加 50% 上传惩罚（`cost += max(cost/2,1)`），驱逐仍按激活时记录的成本扣减。viewer 仅在 `--cost-budget` 下每帧构建 mask。`[sched]` 汇总行新增 `ioPending=` 遥测。
  - 证据：stress_310k `--cost-budget --instance-pool-slots 2 --motion-test`：`ioPending=61`、`activeCost=619157 totalCost=619849`、active=206576/310000、51.1 fps；同场景不限池（全驻留）：`ioPending=0`、`activeCost=619852 totalCost=619853`、active=310000/310000、54.0 fps；multigeom 限池：`ioPending=0`（单 chunk 全驻留）、`activeCost=127965 totalCost=127970`、51.2 fps。gates 6/6 PASS、frame-hash 不变。
  - [x] 材质/纹理成本项（2026-12-08）：tile 成本按实例引用的材质加权——带纹理材质 ×2.0，普通材质 ×1.25，默认材质 ×1.0；归一化均值保持不加权，因此权重会改变 tile 间的相对成本。
  - 证据（`--cost-budget`，离屏）：ferrari（16 材质、无纹理）`totalCost=126`（≈1.25 × 面积项 × 51 实例）；textured_triangle（带纹理）`totalCost=4`（2.0 × 面积项）；stress_310k（无材质）`totalCost=619852`，与加入材质项之前一致。gates 8/8 PASS、frame-hash 不变。
  - [x] 与 BudgetController 的耦合（2026-12-08）：cost cap 的固定 3%/帧增长改为按实测余量校准 `sustainable = activeCost * capGrowMs / controllerMs`，钳制在 [3%, 25%]/帧；`[sched]` 遥测新增 `cap=` 与 `acost=`。
  - 证据：stress_310k `--cost-budget --motion-test`：cap 在第 2 个采样点（t=0.05s，约 4 帧）即达 `totalCost=619852`；旧 3%/帧从 25% 起步需约 47 帧（≈0.8s）。之后 ctrl 超过收缩阈值时 cap 冻结在当前活跃集 `605929`。
- [x] **调度开销与数据结构**（2026-12-08）：
  - 测量修正：`sched` profile zone 原先包住了整个 render 块（误把 render+Hiz 算进调度）；现只包 `scheduler->update()`（`src/viewer/main.cpp`）。
  - 测试资产：用 `fbx2fvm --tile-size 4` 从 stress_310k.fbx 生成 `stress_310k_tinytiles.fvm`（77,500 tiles），补上本机缺失的大 tile 数场景。
  - 优化（`src/gpu/pipeline.cpp`）：排序键预计算（比较器只剩两次数组读）；defer-age 仅在启用救援时维护；驱逐冷却仅在有待冷却 tile 时递减；全量激活后跳过优先序遍历；`PrefetchVirtualMemory` 限频到每 4 次 update 且在完成后不再调用。
  - 证据：`sched` 平均 7.5 us（303 tiles）与 1.01 ms（77.5k tiles，静止/运动同量级，约 13 ns/tile）；gates 6/6 PASS（occlusion_walls_proxy 已由本地 FBX 重新生成并转为 PASS）、frame-hash 不变。剩余：若未来场景达到百万级 tile，再考虑增量排序/分层结构。
- [x] **流式加载/驻留闭环**（2026-12-08，第一步）：
  - 预取失败回退：Scheduler 的 `Prefetched` 标记原先是乐观写入；现在 `PrefetchVirtualMemory` 失败时回滚这些标记（`src/gpu/pipeline.cpp`）。`FVM_PREFETCH_FAIL_TEST=1` 强制失败路径用于验证。
  - 驻留一致性遥测：`FVM_RESIDENCY_DEBUG=1` 每 60 帧把 tracked 计数与按状态数组重算的实际值一起打印。
  - 证据：正常运行 `[residency] prefetched=8/8 resident=31821/31821`（无漂移）；故障注入运行 `prefetched=0/0`（回滚生效，不会虚报已预取）。gates 6/6 PASS、frame-hash 不变。
  - 已存在并保留：实例 chunk 池 LRU + 几何 slab + 预算化上传（`Pipeline`），实例 chunk 加载按 HiZ 可见优先、再由距离排序。
  - [x] 跨模块优先级（2026-12-08）：`ProgressiveScheduler::tilePriorities()` 暴露最近一次重排的每 tile 屏幕优先级；`Pipeline::setTileLoadPriority()` 接收后，`render()` 的实例 chunk 加载顺序改为“调度优先级降序 → HiZ 可见 → 眼距”，viewer 每帧在 render 前传入（`src/viewer/main.cpp`）。
  - 证据：Release 编译通过；gates 6/6 PASS、frame-hash 不变；`--instance-pool-slots 1/2 --inst-residency-test` 均 PASS（`[inst-residency] chunks=5 slots=1 resident=1 loads=1 ...`，slots=2 时 loads=2）。定量前后对比受限：本地资产只有 5 个实例 chunk，驻留几乎不抖动，无法体现加载顺序差异；需 pipe_network_1m（17 chunks）等大资产才能测出收益。
  - [x] 几何 slab 加载顺序接入调度优先级（2026-12-08）：`ensureGeometryForActive` 按“引用该 chunk 的活跃 tile 的最高调度优先级”排序加载（同优先级按 chunk id），每帧加载量仍受统一 IO 配额限制。
  - 证据：stress_multigeom `--geom-slab-slots 2 --geom-slab-chunk-geoms 1 --geom-residency-test` 前后均为 `[geom-residency] loads=5 evictions=1 residentChunks=2`、PASS；本机资产只有 8 个 slab chunk，顺序收益不可测，需更大几何集。
  - [x] 驱逐后记录失效（2026-12-08）：被驱逐 chunk 的 `GeometryRecord.count` 置 0，cull 着色器跳过 `count==0` 的几何；slab 初始化时先使全部记录失效再预载。此前未驻留/已驱逐的几何会用旧偏移读到别的 chunk 的网格（静默错画，validate 无法发现）。
  - 证据（stress_multigeom，8 chunks）：`--geom-slab-slots 1 --geom-residency-test` PASS（loads=3 evictions=1 residentChunks=1，visible=7775）；`--geom-slab-slots 8 --validate` => cull-outputs/hide-instance 双 PASS（visible=62020）。
  - [x] 每帧遥测（2026-12-08）：`GeometryResidencyManager` 增加 `loadsThisFrame/evictionsThisFrame`（`ensureGeometryForActive` 每帧清零），窗口模式与离屏的 1Hz 行输出 `[geom-slab] loads/frame=.. evictions/frame=.. residentChunks=../.. slots=..`；模型重载路径 `loadModel` 已调用 `applyVramBudget` 重新评估 slab/实例池上限。
  - 证据（离屏）：slots=2 => `loads/frame=0 evictions/frame=0 residentChunks=2/8`、`geom-residency-test PASS`；slots=1 => `residentChunks=1/8`、PASS；`--validate --all-tiles`（参考模式 slots=8）=> `residentChunks=8/8`、cull-outputs/hide-instance 双 PASS。稳态 0 次/帧说明无抖动（高优先级 chunk 被保护）；gates 6/6、frame-hash `0xbd2e4a53a1eed5a6`。
  - [x] 参考模式与降级模式分离（2026-12-08）：`--validate` 时几何 slab slots 自动提升到 chunk 数（与 `--all-tiles` 关闭 maxActive 同理），`--geom-slab-slots 1 --validate` 现在打印 `[geom-slab] chunks=8 slots=8` 并双 PASS；非验证模式仍保留 1-slot 降级行为（`chunks=8 slots=1`、`geom-residency-test PASS`）。
  - [x] 优先级感知驱逐（2026-12-08）：`ensureGeometryForActive` 把每 chunk 的最高调度优先级写入 `GeometryResidencyManager::chunkPriority`；`ensureGeometryChunkResident` 选 victim 时先比优先级（低者先驱逐），同优先级再按 LRU。无优先级信息时退化为纯 LRU。证据：`--geom-slab-slots 2 --geom-slab-chunk-geoms 1 --geom-residency-test` => `loads=5 evictions=1 residentChunks=2`、PASS；`--validate --all-tiles` 同参数（参考模式 slots=8）=> cull-outputs/hide-instance 双 PASS。
  - [x] tile→chunk 预计算（2026-12-08）：`configureGeometrySlab` 时对每个 tile 预计算唯一的几何 chunk 列表，`ensureGeometryForActive` 每帧由 O(活跃实例) 的实例扫描降为 O(活跃 tile × 每 tile chunk 数)。新增 `geom_active` profile zone 与 `[geom-slab] scan=` 遥测（旧路径保留为映射缺失时的回退）。证据（stress_310k，slab 开启）：`scan=282`（活跃 tile 数）对比活跃实例 288,496；`geom_active` 平均 0.015 ms/帧。顺带修复 `profile.h` 中两个非 inline 函数在多 TU 链接时的重复符号错误。
  - [x] 实例驻留排序键与纹理 touch 预计算（2026-12-08）：activeTiles 排序先算 `(调度优先级, HiZ 可见, 眼距²)` 键再排序（`FVM_LEGACY_INST_SORT` 保留旧比较器做同二进制 A/B）；纹理 LRU touch 改为遍历预计算的 tile→纹理条目列表。证据（77.5k-tile 运动，同一二进制）：`inst_sort` 4.31 ms -> 3.40 ms（−21%，当时占帧 19.1% -> 16.1%）。纹理扫描项验证：给纹理 fixture 补上单个 tile 记录后（`textured_triangle_tiled.fvm`），`[tex] ... scan=1`（1 个活跃 tile × 1 个纹理条目），颜色哈希 `0x88932e0ba7daa442` 与无 tile 版本完全一致，证明预计算 touch 路径真实执行且不影响渲染。gates 14/14、frame-hash 不变。
  - 剩余：几何驻留仍是整 buffer/chunk 粒度；chunk 级顺序收益待大资产验证。
- [x] **帧时间子系统切片（可选）**（2026-12-08，第一步）：
  - profile 输出新增 `share%` 列（占各 zone 合计时间的比例；zone 可能重叠，仅作预算总览，`src/core/profile.h`）。
  - Hi-Z 帧切片：`controllerMs` 超过目标死区时金字塔隔帧重建（`src/viewer/main.cpp`）；金字塔只供保守 tile 测试与调度排序提示，多一帧陈旧是安全的（相机运动本就跳过测试）。
  - 重排节流：连续运动时最多每 2 次 update 重排一次（`_resortMinFrames`，`pipeline.h/cpp`）。
  - 证据：stress_310k share：render 58.9% / swap 37.3% / hiz 1.8% / sched 0.3%；77.5k-tile 运动场景：render 60.9-75.4% / sched 19.2-30.8% / hiz 2.0-2.1%。gates 6/6 PASS、frame-hash 不变。本机计时噪声大（同配置 sched 在 1-8 ms 间波动），未宣称稳定收益。
  - [x] IO/上传预算统一（2026-12-08）：`BudgetController::ioLoadBudgetFor(interacting)` 作为单一控制器输出：死区内不限流（0，保持旧行为）；GPU 成本超过收缩阈值时，交互期每帧 1 个 chunk、空闲 2 个。实例池（`setInstanceMaxLoadsPerFrame`）与几何 slab（`setGeometryMaxLoadsPerFrame`）同时消费，`--chunk-load-budget` 仍可覆盖。`[sched]` 遥测行新增 `io=` 字段（`src/viewer/telemetry.cpp`）。
  - 证据：stress_310k motion 遥测中 `io` 随 `ctrl` 变化：`ctrl<13` 时 `io=0`；`ctrl>13` 时空闲 `io=2`、交互 `io=1`（本次采样分布 0×5、2×3、1×10）。gates 6/6 PASS、frame-hash 不变。
  - [x] 构建预算（重排节流）也由同一控制器驱动：`ctrl<13` 时 `rs=2`（每 2 次 update 重排），超阈值时 `rs=4`；遥测行新增 `rs=` 字段。证据（stress_310k motion）：17 条采样中 ctrl<13 全为 `rs=2`，ctrl>13 全为 `rs=4`。
  - [x] HUD 帧切片（2026-12-08，**已按用户要求移除**）：曾实现 `overDeadzone()` 时隔帧重建 HUD；用户要求选择模型后 HUD 不得自动隐藏，因此 HUD 现在始终每帧渲染（`budget_controller.h` 仅保留说明）。事件泵本就不可切片。
  - [x] HUD 固定显示（2026-12-08）：默认 `--hud-pin`（`--no-hud-pin` 可关），两个面板使用 `ImGuiWindowFlags_NoCollapse` 且每帧检测到折叠就强制展开，避免误点导致隐藏。
  - [x] HUD 合成状态复位（2026-12-08）：ImGui 绘制前显式复位 framebuffer 0、viewport、color mask、depth/cull/scissor，绘制后恢复场景状态。防止模型加载/驱逐路径遗留的 GL 状态造成“ImGui 顶点已生成但画面不可见”的叠加问题。验证：ferrari 深度哈希不变（`0xb1ed120349194786`），带 HUD 与 `--no-hud` 颜色哈希不同（`0xebf40a7d4c53508d` vs `0xaf542e379d79b85b`）说明 HUD 正常合成。
- [x] **上层能力解锁调度收益**（2026-12-08，跟踪表）：`docs/SCHEDULING.md §8` 新增“上层能力 ↔ 调度收益跟踪”表，覆盖纹理/材质、排序透明、大网格拆分、VRAM cap 验证、LOD（不采用）、TAA/MRT、深度预通道、选择/隔离、逐面材质，逐项标注现状来源、对调度的影响与下一步。关键发现：TAA 抖动使 `viewProj` 每帧变化，会触发每帧重排（已由重排节流缓解，待实测）。后续随各项落地更新该表。

## Notes
- Orbit pole fix (2026-12-09): near ±90° pitch the right-axis cross product degenerates and `atan2(x, y)` is ill-conditioned, which made the camera jump up/down. `OrbitCamera::orbit` now falls back to the azimuthal right vector `(cos yaw, -sin yaw, 0)` and keeps the previous yaw when the pitch clamp engages.
- Orbit pivot jump (2026-12-09): after a pick (`pivot != focus`) the first drag re-projected focus along the VIEW direction from the pivot, teleporting focus and the image by up to |pivot - focus| (view-matrix element delta 51.24 on the first event). The re-projection was removed - rotating focus around pivot already preserves the distance. Recorded-drag simulation (120 up + 120 down events, 5 px each, pivot 30 units away): matrix element delta per event median 0.532, max 0.653, first 0.584 => continuous; pitch monotonic in each phase; pole crossing max 0.030 rad/step.
- Orbit clamp drift (2026-12-09): while pinned at the ±89° pitch clamp the focus kept rotating around the pivot on every event, so the camera drifted even though the view direction was frozen - the visible up/down jump at the pole. Focus now rotates by exactly the CLAMPED rotation (zero at the clamp): 40 further up-events at the clamp give eye drift 0.00000 (matrix delta 0.00000).
- Orbit pole yaw flip (2026-12-09): the ±89° clamp tested `asin(dirNew.z)` of the ALREADY-rotated direction. A coalesced drag event (10-15 px = 0.06-0.09 rad, routine when OSG merges mouse moves) that swept past the pole came out of `asin` on the far side at 87.6 deg - below the clamp, so it was accepted - while the horizontal component had reversed, making `atan2` return yaw + pi. The windowed log showed yaw alternating 0 <-> pi at pitch 1.528/1.553, which mirrors the image (the reported up/down jump). Fix: clamp `elevation + dpitch` (the rotation delta) instead of the post-rotation asin, so the camera stops exactly at 89 deg with the azimuth intact. Windowed app evidence (posted Win32 drags, 176 events, 5 px moves coalesced by OSG): yaw max step 0.000000 rad, pitch max 1.55334, pivot NDC drift 0.00005 (0.02 px) and the first pivot NDC matches the press pixel NDC to 0.002 px. Offscreen orbittest: pivot screen drift 0.04 px; 15 px/event pole sweep drift 0.43 px with no yaw flip.
- Model-selection refit (2026-12-09): `fitViewDistance` grew by `1/cos(pitch)`, which diverges near the pole - selecting a model while pitched up threw the camera very far away. The pitch factor is now clamped to 5x: fit at 89° is 34.158 vs 6.832 at 0° (ratio 5.00) instead of ~57x.
- Offscreen testing (2026-12-08): `--offscreen` creates a pbuffer context instead of a window (no HUD, no input pump), for background/CI runs. Verified: stress_310k `--all-tiles --benchmark 3 --frame-hash --no-hud --offscreen` => `depth-hash=0xbd2e4a53a1eed5a6` (same as the windowed baseline), 65.4 fps offscreen. `tools/run_gates.py` now appends `--offscreen` to every gate command: whole suite runs without a window and still reports 6/6 PASS with frame-hash `0xbd2e4a53a1eed5a6`.
- Transparency two-pass (2026-12-09): ferrari alpha was present at all three layers (instance colors, triColors, materials; 9/51 geometries transparent) but dropped at render: AlphaBlend defaulted off, the vertex stage let material RGBA wholly override instance color, and the fragment stage ignored triColor/texture alpha. Now: upload-time per-geometry classification (`classifyTransparency`), opaque runs first with depth writes on, transparent geometries far-to-near by geometry center with blend on and depth writes off (incl. rescue segment); alpha = instance x material x triColor x texture. `AlphaBlend` defaults on; `--no-alpha-blend` restores the legacy opaque path bit-identically (ferrari depth-hash `0xb1ed120349194786`). Default ferrari: depth `0xd682b5546839de6a`, color `0x1fd47975257d1f2a`. Limits: per-geometry (not per-instance) sorting, mixed-alpha geometries classified whole, no feature edges on transparent geometries. Evidence: BENCHMARK §51.
- Deep-review deferred items (2026-12-09, §52 fixed the rest; 2026-12-10 batch fixed several): interaction LOD proxy draws transparent geometries as opaque solid boxes (temporary during drag); vertex colors are dropped by the converter but now warn (embedded textures are converted since 2026-12-11); FVM reader bounds checks (section sizes vs header counts, uint64 offset overflow) are in place and gated by `tools/fvm_bounds_test.py` (3/3 malformed cases rejected). Fixed 2026-12-11: patchCmdBuf rebuilds chunk commands from the CPU template captured at slab init (no readbacks); TAA jitter no longer invalidates the scheduler order. Fixed 2026-12-10: geometry names serialized; `--pick-test` now requires a real hit (encoded instance + depth < far); validate covers edge/proxy/rescue/transparent segments; HUD Hierarchy/SceneGraph keyed on path + count; bindless buffers and textures made non-resident before delete; `--orbit-pitch` clamped; CLI warns on unknown flags / missing values.
- No push. Changes are local/uncommitted.
- Do not break gates/hashes when adding format features (optional sections only).
