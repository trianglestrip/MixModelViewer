# Navisworks Format & Rendering Research

Date: 2026-12-03. Research question: can the Navisworks native formats (NWD/NWC/NWF)
be parsed from open-source projects, and what do the format and the renderer teach
us about large-model optimization? Everything below is sourced; the goal is a set of
actionable takeaways for our FVM / GPU-driven renderer, not a format spec rewrite.

## 1. Sources found

| Source | What it is | Verdict |
|---|---|---|
| [IOExtend/NwcIO](https://github.com/IOExtend/NwcIO) (MIT, .NET 8/10) | Clean-room reader **and writer** for .nwc/.nwd/.nwf: scene tree, meshes, transforms, GUIDs, materials, properties; GLB/OBJ/IFC/JSON export. Ships `docs/format-notes.md`, a deep binary dive into the `#LcUStream-V1.1` container. | **Best available.** The only public project that parses the binary format directly. |
| [thecandidstartup.org](https://www.thecandidstartup.org/2023/03/27/navisworks-graphics-pipeline.html) — Tim Wiegand | Blog series by the engineer who **created the Navisworks format** (1994 onward): file formats, graphics pipeline, and a Nanite comparison. | **Primary source.** The rendering-philosophy material exists nowhere else. |
| [PRONOM fmt/859](https://pronom.nationalarchives.gov.uk/fmt/859) | UK National Archives format registry: signature `#LcUStream-V1.1 binary double release C lichunk-007…`, versions `navisworks:120…448`. | Confirms container identity + versioning. |
| Autodesk docs (Performance page, file formats) | Official statements: NWD/NWC/NWF roles, "merge duplicates" instancing, tree collapse, parametric primitives, memory limits, lazy NWD loading. | Confirms productized behaviours. |
| Vinny-Environment/nwcreate2swig | SWIG wrapper around Autodesk's **official NWcreate C++ API** (`LcNwc*` classes) for *writing* NWC. | Explains the `Lc*` class naming; write path only, needs Autodesk libs. |
| kanatip-k/navisworks-mcp, andreacoi/nwd_parser, IronPython shells | Depend on the Navisworks API or parse exported HTML — not the binary format. | Excluded. |

Bottom line: the format has **no official specification** ("the format is whatever
the Navisworks code writes out" — Wiegand). NwcIO's reverse-engineered grammar plus
Wiegand's architecture posts cover both the bytes and the *why*.

## 2. Container format (`#LcUStream-V1.1`, internal version 448)

A .nwc/.nwd is **not** one stream; it is a sequence of ASCII-headed partitions, each
followed by back-to-back zlib (RFC 1950) streams:

```
#LcUStream-V1.1 binary double release C lichunk-008      <- partition 0 header
#LcUStream-V1.1 binary double release utf8 navisworks:448 lizlib   <- partition 1
<zlib stream> <zlib stream> ...                            <- back to back
<footer: Blowfish-encrypted Adler-32 dir checksum | u64 offset to partition 1 |
         copy of the partition-0 header line>
```

Key mechanics from NwcIO's `format-notes.md`:

- **`LcOpDBCache` directory** (partition 1): entry list
  `[name][flags][pad8][offset u64][length u64][a][b]`; `flags` 1 = zlib stream,
  3 = raw; `(a,b)` shapes distinguish single zlib vs. a run of zlib streams with a
  4-byte prefix. This directory is what makes **random access into the file** possible.
- **Named segments** map 1:1 to subsystems:
  `LcOpNwdLogicalHierarchy` (scene DAG), `LcOpNwdSpatialHierarchy` (preorder tree of
  int32 tags), `LcOpNwdFragments` (instances), `LcOpNwdGeometry` (chunked geometry +
  TOC), `LcOaPartitionProps` (property chunks), `LcOpGuidStore`, XRef table (JSON).
- **Geometry chunk stream**: TOC `[N][ch][ch x compressed size][N x record length]`;
  records are 8-byte aligned and may straddle chunk boundaries; chunks are the unit
  of lazy loading; the TOC is the last stream.
- **Footer checksum**: Adler-32 over the directory entries, encrypted with a fixed
  Blowfish key — integrity, not security.
- Versioning: any format change bumps the version; old readers skip unknown
  streams. Features were added for a decade without breaking the container.

## 3. Geometry encoding (class 94 triangles / 95 lines / 96 points)

One geometry *record* per fragment (instance) placement, with aggressive
encoding-for-size:

- Vertices: raw `f32` xyz; indices as **triangle strips** (`L` strip lengths, odd
  strips alternate winding) — strip encoding is what made GL 1.x-era rendering fast;
  today it is purely a size optimization.
- Normals: palette + bit-packed indices, quantized to 16-bit (.nwc) or 8-bit (.nwd),
  three two's-complement components normalized — essentially the same oct/quantized
  normal trick our FVM uses.
- UVs: optional, either raw or quantized with a stored min/max box.
- Colors: ABGR palette; palette entries referenced by **PACKED bit-packed indices**
  and delta-compressed by a **TOKENS map code** (run / reverse-copy / repeat / axis
  codes / E0-EF two-byte copy / F0 three-byte literal) — a bespoke entropy stage on
  top of zlib.
- Fragments (`LcOpNwdFragments`): class 13 record =
  `[triangle count][seq][ptr pose][ptr appearance][ptr geometry]`; poses are class
  14/15/16 (`t`, `t+quat`, `t+quat+uniform scale`, double precision, negative scale
  = mirror + winding flip); geometry refs are class 93 =
  `[6 x f32 bbox][3 x f64 centre][radius][key][record index]`.

So at the storage level Navisworks already is: **shared geometry + per-instance
transform + per-instance bbox**, i.e. exactly the instancing model of our FVM
instance table, with a bbox attached to every instance instead of only per geometry.

## 4. Data model: three graphs (from Wiegand's post)

1. **Logical scene graph** — DAG mirroring the source CAD structure (Selection Tree,
   Properties). Nodes carry name, class, source id (DWG handle / RVT element id),
   transform, material, property attributes.
2. **Instance tree** — the DAG flattened into a tree of *paths*; used for selection.
   Not serialized; rebuilt on load.
3. **Spatial graph** — the render/cull/pick/clash structure. Leaves are
   **self-contained instances: bounding box + transform + material + geometry**,
   geometry and materials shared between instances; large logical objects are
   **split into multiple instances** so spatial operations stay fine-grained.
   The hierarchy over instances is an **R-tree variant**.

Typical file composition: **45% geometry, 45% properties, 10% everything else** —
which is why geometry and properties (not the scene graph) get the granular
chunked/paged treatment.

## 5. Rendering optimization methods (the actual "secret sauce")

From "The Navisworks Graphics Pipeline" (Wiegand) + the Performance settings page:

| # | Technique | Mechanism |
|---|---|---|
| 1 | **Frame-budget priority traversal** | User sets a *desired frame rate*. The BVH is traversed in **view-dependent priority order** (nearer to camera = higher, larger on screen = higher). When the frame's time budget is exhausted, the remaining low-priority instances are simply culled. Detail drops out while interacting, fills in when idle. |
| 2 | **Instancing ("merge duplicates")** | Identical items are stored once and stamped to other locations. Applied at convert / append / load / save-NWF time (Product option). Trees can be collapsed (composite objects / objects / layers / file level) to cut logical size — unless nodes have unique properties/materials. |
| 3 | **Mesh conditioning at convert time** | Duplicate + degenerate triangles removed, winding made consistent, normals generated; **large meshes (> a few thousand triangles) are split** — first by manifold-connected pieces, then by spatial subdivision. Prioritized traversal and clash detection depend on "reasonable size geometry". |
| 4 | **R-tree spatial hierarchy** | Built once at Prepare over the flattened instance list; drives frustum culling, priority traversal, picking, clash broad-phase. |
| 5 | **Software occlusion culling** | Hardware occlusion queries were tried and abandoned (query overhead exceeded the culled work on some scenes). Replaced by an **SSE software rasterizer on a dedicated CPU core** with a small fixed-length queue of occluder renders + tests. When the queue is full, instances bypass the culler straight to the GPU so the GPU never starves. The first instances picked by priority traversal are the biggest occluders, so hit rates are high. **Up to 3x reduction in render time.** |
| 6 | **Predictive streaming** | Everything except geometry + properties (~10% of file) loads up front. Geometry chunks are serialized *in default-view priority order*, so the initial load is nearly sequential. During rendering the traversal order is known ahead of time, so **IO is issued early** for chunks that will be needed. Resident memory keeps only a "Geom Ref" stub (file id + chunk id) per instance. |
| 7 | **Property paging** | Properties of many nodes are packed into 64KB chunks *in logical traversal order*; a root directory maps node ranges to chunks. Loading one object drags in its neighbours — negligible for single lookups, optimal for full traversals. |
| 8 | **Dynamic VBO consolidation (Simplify)** | Pool of fixed-size VBOs; instances sharing material + render state accumulate into the same VBO and upload only when full. **Per-vertex colours and translate/scale transforms are baked into vertices during the copy**, so most instances of a typical model consolidate together. This is a CPU-era substitute for what we do with `gl_BaseInstance` instancing. |
| 9 | **Parametric + point-cloud LOD** | Cylinders stay parametric (2 points + radius) and are tessellated to a **view-dependent LOD** in the Simplify stage; ReCap point clouds arrive pre-split into cubes, each cube an instance loaded/rendered at its own LOD. |
| 10 | **Disk compression** | zlib over fixed **64KB segments** of the geometry chunk stream: compression nearly as good as whole-stream, while every segment stays independently decompressible. NWD is roughly 20-80% the size of the source CAD file depending on content. |

Two structural notes worth internalizing:

- The **cull stage runs on CPU with 2 cores** (one traversal, one API feeder); the
  occlusion culler was added precisely because spare cores existed. Navisworks is
  *not* GPU-driven — its asymptotics come from the instance/BVH/priority design,
  not from compute shaders.
- Lazy loading is why "Close NWC/NWD files on load" exists: normally NW keeps the
  file open and pages from it; checking the option forces a full load first.

## 6. Comparison with FVM v3 / our GPU-driven viewer

What we already have (in several cases deliberately *past* Navisworks):

| Concern | Navisworks | FVM v3 (ours) |
|---|---|---|
| Storage layout | zlib 64KB segments, chunk TOC, lazy decompress | flat sections, **mmap zero-copy, no decompression** (0.3 ms load vs their decompress-per-chunk) |
| Instancing | fragments: shared geometry record + pose + bbox | `geometryId` sharing; **no per-instance bbox** (only per-geometry) |
| Spatial queries | R-tree over instances (render/pick/clash) | flat `tileId = i/4096` index buckets — **not spatial** |
| Culling | CPU BVH traversal + priority + software occlusion | GPU compute frustum cull + indirect draw (1 draw call) |
| Progressive | frame-budget priority traversal, detail drops on interaction | per-frame tile activation budget (order-independent of view) |
| Properties | 64KB chunks in traversal order | flat name/key/value blobs in the mapped file |
| Draw batching | CPU VBO consolidation with baked transforms | `glMultiDrawElementsIndirect`, transforms applied in the vertex shader |
| Vertex encoding | f32 + strips + palette/token entropy coding | i16 positions + oct i8 normals (8 B/vertex), raw |

## 7. Actionable takeaways for fbxViewer (ranked)

1. **Spatial tiles with per-tile AABB (backlog #1, now validated).** Navisworks
   attaches a bbox to *every instance* and builds an R-tree over them; all spatial
   ops ride on it. Our `tileId = i/4096` buckets are index-order, not spatial, so
   tile-level culling would be ineffective on real models. The converter should
   sort instances into spatial order (e.g. Morton order of their cell, chunked into
   fixed-size tiles) and write a **tile table section** (AABB + instance range per
   tile); the cull shader then rejects whole tiles before per-instance work. This
   is also the prerequisite for out-of-core tile streaming.
2. **View-dependent progressive scheduling.** Our scheduler activates tiles in a
   fixed order; Navisworks prioritizes by camera distance + screen-projected size
   and *stops when the frame budget is gone*. On the GPU-driven path the analogue
   is: rank visible tiles by distance/size, cap the number of indirect commands
   (or instances) submitted per frame, backfill idle frames.
3. **Occlusion culling.** Their software occlusion buffer buys up to 3x on typical
   scenes *because* priority order front-loads the big occluders. For us the modern
   equivalents are GPU Hi-Z / depth-pyramid culling in the compute pass, with the
   same "bypass when the culler can't keep up" escape hatch.
4. **Mesh conditioning in the converter.** Dedup + degenerate removal, consistent
   winding, normal generation, and **splitting meshes larger than a few thousand
   triangles** (manifold split, then spatial split). This is what makes per-tile
   culling, picking and clash detection fast later; it costs one pass at convert
   time.
5. **Aggressive geometry dedup at convert time.** FBX files commonly carry
   per-node copies of identical meshes. Hash vertices+indices per mesh and merge
   duplicates into one shared geometry — this is literally Navisworks' "merge
   duplicates", and it multiplies our instancing efficiency (fewer geometries ->
   fewer indirect commands -> better GPU-driven batching).
6. **Optional compressed distribution variant of FVM.** If FVM files ever travel
   over a network, adopt their 64KB-segment zlib scheme (segment directory +
   per-segment zlib) so a compressed file still supports random-access tile
   streaming; keep the current raw layout as the local/mmap fast path.
7. **Property chunks grouped by tile.** Our flat property table is already
   mmap-friendly; grouping property blobs in tile order (their trick) would let a
   future out-of-core build page properties with the tiles that own them.
8. **Not worth copying:** triangle strips + palette/TOKENS entropy coding (a GL
   1.x-era size optimization; our quantization + raw mmap beats it on load time),
   and the CPU VBO consolidation (replaced entirely by GPU instancing).

## 8. Reproduce / dig deeper

```text
# Binary grammar of the container
https://github.com/IOExtend/NwcIO/blob/main/docs/format-notes.md

# Architecture + pipeline by the format's creator
https://www.thecandidstartup.org/2023/10/30/navisworks-file-formats.html
https://www.thecandidstartup.org/2023/03/27/navisworks-graphics-pipeline.html
https://www.thecandidstartup.org/2023/04/03/nanite-graphics-pipeline.html

# Format registry signature
https://pronom.nationalarchives.gov.uk/fmt/859
```

A practical next experiment: export one of our benchmark FBX files to NWD via a
Navisworks trial, open it with `nwcio model.nwd model.json --report`, and compare
fragment counts / geometry-record sharing against our converter's output on the
same asset — that would quantify how much "merge duplicates" gains on real CAD
content before we implement dedup in fbx2fvm.
