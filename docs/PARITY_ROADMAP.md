# Converter & Renderer Parity Roadmap vs Navisworks

Date: 2026-12-03. Scope: how `fbx2fvm` (conversion) and `fvm_viewer`
(GPU-driven rendering) should match Navisworks' capabilities for the target
workload - ~310k FBX instances, mostly static scenes, per-instance
select/hide/property query, low memory, fluid large-scene display.

Inputs: `NAVISWORKS_RESEARCH.md` (format + data model),
`NAVISWORKS_PIPELINE.md` (rendering pipeline). Measured results land in
`BENCHMARK.md`.

## 1. Pipeline stage mapping

| Navisworks stage | Our equivalent | Status |
|---|---|---|
| Prepare (tessellate, clean, split) | `fbx2fvm` extract + quantize (ufbx) | partial - no mesh conditioning |
| Load (streaming, async IO) | mmap zero-copy whole file | different bet - see 4.4 |
| Flatten (instance list, BVH) | flat instance table + tile table | tile table is index-order today |
| Cull - frustum | GPU compute, per-instance planes | works, no hierarchy yet |
| Cull - priority/budget | per-frame tile budget, view-independent order | order not view-dependent |
| Cull - occlusion | none | gap |
| Simplify (VBO pool) | `glMultiDrawElementsIndirect`, 1 draw call | already past Navisworks |
| Vertex (bake transform) | `gl_BaseInstance` + vertex-shader dequant | already past Navisworks |
| Interact (select/hide/props) | 1x1 pick FBO, hide/restore, flat property query | parity mostly reached |

## 2. Capability parity matrix

| Capability | Navisworks | fbxViewer today | Gap / action |
|---|---|---|---|
| Scene flattening | semantic tree -> flat instance list, kept separate | flat instance table from FBX nodes | parity; keep property tree on the CPU side |
| Instancing | "merge duplicates" at convert/append/load/save | shares geometry via FBX node->mesh mapping only | no hash dedup of identical meshes - converter work |
| Per-instance spatial data | bbox on every instance, R-tree over them | `tileId = i/4096` index buckets, not spatial | **Morton-ordered spatial tiles + per-tile AABB** |
| Frustum culling | CPU BVH traversal | GPU per-instance plane tests | add tile-level pre-pass (two-phase cull) |
| Frame budget | desired-fps priority traversal, stop when out of budget | fixed tile activation order | view-dependent tile priority + measured-time budget |
| Occlusion culling | CPU software rasterizer, up to 3x | none | GPU Hi-Z depth pyramid in the compute pass |
| Draw batching | CPU VBO consolidation with baked vertices | 1 MDI call, no vertex copies | done - do not copy their method |
| Progressive display | budget drops detail while navigating | fixed-order tile budget | same budget, priority = camera distance/size |
| Loading | lazy chunks, predictive IO, resident stubs | whole-file mmap, 0.3 ms | mmap is the local fast path; out-of-core later (4.4) |
| Properties | 64KB chunks in traversal order | flat blobs in instance order | group blobs in tile order when tiles land |
| Select/hide/isolate | tree semantics, isolation sets | single-instance pick + hide/restore | selection sets / subtree hide later |
| Section / measure / clash | product features | none | out of scope for the renderer benchmark |

## 3. Converter roadmap (fbx2fvm)

### 3.1 Spatial Morton tiles + tile AABB table (P0 - LANDED 2026-12-03)

- Sort instances by Morton code of their normalized world position; chunk the
  sorted order into fixed-size tiles (1024 instances/tile, `--tile-size`); each
  tile gets an AABB (grown by every member's world half-diagonal) and a
  contiguous instance range; intra-tile instances are sorted by `geometryId`.
- New FVM section `kSectionTileTable` (kind 10): 48 B per tile -
  `vec4 minAabb, vec4 maxAabb, u32 instanceOffset, u32 instanceCount, 2 x pad`
  - so the tile table uploads as one SSBO with no conversion.
- `tileId` becomes the tile index; the `tile` property value follows.
- `--tile-size 0` writes legacy index-bucket files so both culling strategies
  A/B from the same binary.
- Result: correctness gates (validate + pick + hide regression) pass on both
  file variants; the perf verdict on Iris Xe is mixed - see
  `BENCHMARK.md` section 9.6 (per-group overhead on the Intel driver swamps
  the compute savings; RTX retest pending). The structure is the prerequisite
  for 4.3 (occlusion) and 4.4 (streaming).

### 3.2 Mesh conditioning (P1)

- Remove duplicate + degenerate triangles, consistent winding, normal
  generation (ufbx does normals; add the rest).
- Split meshes beyond a few thousand triangles - manifold split first, then
  spatial split - so tiles stay fine-grained on real CAD assets.

### 3.3 Geometry dedup (P1)

- Hash (quantized vertices + indices) per mesh; merge duplicates into one
  geometry so instances share it. This is Navisworks' "merge duplicates" and
  it multiplies MDI efficiency: fewer geometries -> fewer commands -> fewer
  wasted indirect slots.
- Measure on a real FBX with duplicated per-node meshes (synthetic scenes
  already share geometry, so gains show only on real assets).

### 3.4 Property blob grouping (P2)

- Reorder property records into tile order so future out-of-core builds page
  properties together with the tiles that own them.

## 4. Renderer roadmap (fvm_viewer)

### 4.1 Two-phase GPU cull (P0 - LANDED 2026-12-03)

- Phase 1: one thread per tile, plane-vs-AABB test (p-vertex), writes
  `tileVisible[t]`; skipped entirely when the CPU proves the scene box is
  inside the frustum (`uAllVisible`).
- Phase 2: tileCount x groupsPerTile workgroups, 128 instances each,
  arithmetic addressing (no tile-record loads); workgroups of invisible tiles
  exit before touching instances; legacy files keep the thread-per-instance
  path in the same shader via `uHasTiles`.
- The reset shader zeroes `tileVisible` inside the command stream (no CPU
  `glBufferSubData`).
- Fixed on the way: unbound-SSBO undefined behaviour (branch on a uniform,
  never on `tiles.length()`) - the tile-less file previously drew nothing.
- Result and the Iris Xe perf verdict: `BENCHMARK.md` section 9.

### 4.2 View-dependent progressive schedule (P1)

- Rank tiles by camera distance / projected size; activate by budget as
  today, but in view order; cap instances (or commands) submitted per frame
  from the **measured** frame time, with a target-fps knob (`--target-fps`).
- This is the direct analogue of "Guarantee Frame Rate".

### 4.3 Occlusion culling (P2)

- GPU Hi-Z: build a depth pyramid from the previous frame, test tile AABBs
  against it in phase 1.5, keep the Navisworks escape hatch: if the culler
  becomes the bottleneck (or hit rate collapses), bypass straight to draw.

### 4.4 Out-of-core tile streaming (P2)

- The FVM section directory + tile table already identify per-tile extents.
  A streaming build mmaps the file (or a compressed 64KB-segment variant,
  see `NAVISWORKS_RESEARCH.md` section 7.6) and uploads only tiles near the
  camera, keeping resident stubs elsewhere. The local mmap path stays as the
  fast path for files that fit in memory.

## 5. Non-goals (explicitly not adopted)

| Navisworks mechanism | Why not |
|---|---|
| Dynamic VBO consolidation | vertex duplication + poor per-instance editability; MDI + instancing reaches the same draw-call count |
| Triangle strips / palette / TOKENS coding | GL 1.x-era size tricks; quantization + raw mmap wins on load time |
| CPU-side BVH culling | the compute path scales better; CPU cores are reserved for streaming/decode |

## 6. Measurement protocol

Every roadmap item above lands with a before/after table in `BENCHMARK.md`:

- Full-scene view (all tiles visible) - guards against regressions.
- Zoomed-in view (`--orbit-distance-scale`) - shows the asymptotic win.
- `--validate` + pick regression on both synthetic scenes.
- RSS peak / average from the external sampler.
