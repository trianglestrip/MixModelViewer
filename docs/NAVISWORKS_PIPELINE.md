# Navisworks Rendering Pipeline - Technical Analysis

Date: 2026-12-03. This document organizes the analysis of how Navisworks
organizes, loads and renders large AEC/BIM models, and separates what is
documented fact from what is functional abstraction. It complements
`NAVISWORKS_RESEARCH.md` (binary format + data model research) and feeds
`PARITY_ROADMAP.md` (what our converter and renderer should adopt).

Primary sources:

- [The Navisworks Graphics Pipeline](https://www.thecandidstartup.org/2023/03/27/navisworks-graphics-pipeline.html) - Tim Wiegand, the format's creator.
- [Autodesk Help - Performance options](https://help.autodesk.com) (guarantee frame rate, occlusion culling cores).
- The product behaviour notes in `NAVISWORKS_RESEARCH.md` section 1.

> Navisworks is not a general real-time engine like UE/Unity/OSG. It is a
> scene organization, geometry management, visualization and interaction
> system for BIM/AEC/plant models. Its optimization targets are:
> millions of components, massive duplication, fast progressive display,
> per-component select/hide/isolate/properties, controlled CPU cost under
> heavy draw load, and section/measure/clash on top.

## 1. Logical architecture

Functional layering (an abstraction from observed behaviour, not published
internals):

```
Model data layer          NWD / NWF / NWC / Revit / IFC / DWG
Scene database            Model / Geometry / Instance / Transform / Property
Preprocessing + visibility  Spatial Index / Frustum Culling / Visibility / Selection
Render data organization  Geometry Buffer / Instance / Material / Batch
GPU rendering pipeline    Depth / Opaque / Transparent / Highlight / Section
Viewport output           real-time engineering display + interaction
```

## 2. Flatten Scene (the key design)

The load/prepare path converts the *semantic* scene into a *render* scene:

1. The original model keeps component hierarchy, instance relations and properties.
2. **Prepare** organizes the data rendering needs (tessellation, mesh cleaning,
   spatial subdivision).
3. **Flatten** turns the hierarchical scene into a flat render representation:
   a geometry pool plus an instance list (`transform / material / visibility`
   per instance) and a BVH over it.
4. The GPU side mainly owns material resources.
5. On scene edits, the flat representation and its BVH are **updated
   incrementally**, not rebuilt.

The structural insight: **the semantic tree and the GPU render structure do
not need to share an organization.** A million-component BIM tree flattens to
`geometry pool + instance stream + spatial index`; the original tree only
survives for selection and properties.

## 3. Loading and progressive display

- File metadata loads first; geometry and properties load on demand.
- Geometry supports streaming read + decompress (chunked container, see
  `NAVISWORKS_RESEARCH.md` section 2).
- Rendering can **predict** which instances are needed next and issue async IO
  ahead of the frame that will use them.
- Typical file composition observed: ~10% metadata, ~45% geometry, ~45%
  properties - which is why paging effort concentrates on those two.
- **Guarantee Frame Rate**: the user sets a target fps. While navigating, the
  pipeline spends its per-frame budget on the highest-priority content and
  drops detail; when the camera is idle, missing detail is filled in.

The underlying principle: **control the per-frame workload instead of
simplifying the model.**

## 4. Core algorithms

### 4.1 Priority-based BVH traversal

Not a plain frustum walk. Each component gets a priority from the camera:

```
P_i = f(D_i, A_i, V_i)
      distance to camera, screen-projected area, visibility
```

- Frustum-out objects are culled outright.
- The traversal walks the BVH in priority order; **when the frame's time
  budget is exhausted it simply stops**, leaving low-priority instances out
  of this frame.
- (The formula is conceptual - the real scoring is not public.)

### 4.2 Software occlusion culling

Hardware occlusion queries were tried and abandoned: query overhead and
latency exceeded the culled work on some scenes. Instead:

1. Priority order front-loads the biggest occluders.
2. A dedicated CPU core rasterizes those occluders (SSE software rasterizer)
   into an occlusion buffer.
3. Later instances are tested against the buffer; occluded ones are skipped.
4. **When the occlusion queue is full, instances bypass the culler straight
   to the GPU** so the GPU never waits on the CPU.

Because priority traversal emits large occluders first, hit rates are high;
Autodesk reports up to **3x** render-time reduction. The official help notes
CPU occlusion uses extra cores and that GPU occlusion queries can be a net
loss when most of the model is visible.

### 4.3 Dynamic geometry consolidation (Simplify)

For huge numbers of small meshes:

- A pool of fixed-size VBOs accumulates instances that share material +
  render state; each VBO uploads only when full.
- **Instance colours are baked into vertex colours; translate/scale
  transforms are baked into vertices during the copy.**
- Six small components = six draw calls before; one VBO submission after.

Important caveat: this is a CPU-era substitute for instancing. It reduces
draw calls but duplicates vertex data and fits poorly with per-instance
edits. The modern equivalents - GPU instancing, Multi-Draw Indirect,
bindless resources, GPU-driven culling, meshlets - achieve the same draw-call
count without the vertex duplication.

## 5. Pipeline stages at a glance

| Stage | Task | Techniques |
|---|---|---|
| Prepare | model preprocessing | tessellation, mesh cleaning |
| Prepare | geometry splitting | connected components, spatial subdivision |
| Load | on-demand loading | streaming, async IO |
| Flatten | flat scene organization | instance list, BVH |
| Cull | visibility | priority traversal, frustum |
| Cull | occlusion | software occlusion buffer |
| Simplify | simplification + batching | VBO pool, LOD |
| Vertex | vertex processing | transform, projection |
| Rasterize | rasterization | GPU |
| Fragment | shading | material, lighting |
| Post | post-processing | AA, SSAO, tone mapping |

Note the cull stage runs on **2 CPU cores** (one traversal, one API feeder);
the occlusion culler was added because spare cores existed. Navisworks is
*not* GPU-driven - its asymptotics come from instance/BVH/priority design.

## 6. Comparison with OSG and Unreal

| Concern | OSG | Unreal Engine | Navisworks |
|---|---|---|---|
| Scene organization | scene graph | Actor/Component | scene graph + Flatten |
| Geometry batching | manual | RHI / Mesh Draw | dynamic VBO consolidation |
| Instancing | supported | ISM/HISM | instance + merge strategy |
| BVH | integrate yourself | per-system | core traversal structure |
| Occlusion | extensible | GPU occlusion etc. | software occlusion |
| Frame-rate control | implement yourself | dynamic resolution | priority-based rendering |
| Progressive display | implement yourself | streaming | budgeted detail drop |
| Component interaction | Node/Drawable | Actor/Component | independent component semantics |

## 7. What to borrow, what not to

Borrow (in value order):

1. **Priority BVH traversal + frame budget** - stable frame times under
   navigation; the "guarantee frame rate" contract.
2. **Occlusion culling** - big wins when most of the scene is hidden; on a
   modern GPU the analogue is Hi-Z / depth-pyramid culling with the same
   bypass-when-overloaded escape hatch.
3. **Flatten as a first-class stage** - semantic tree and render structure
   stay separate; incremental updates on edit.
4. **Progressive rendering** - navigation shows the important subset first,
   idle time backfills.
5. **Streaming geometry** - chunked on-demand loading with predictive IO.

Do **not** copy:

1. **Dynamic VBO consolidation** - replaced by instancing + MDI on modern
   GPUs; keep the scheduling/frame-budget idea instead.
2. **Triangle strips / palette + TOKENS entropy coding** - GL 1.x-era size
   optimizations; quantization + mmap zero-copy wins on load time.
3. **CPU-side culling** - the compute-shader path is strictly more scalable;
   the CPU cores are better spent on streaming and decode.

## 8. Open questions worth studying

1. **Priority traversal + BVH**: how to pick the per-frame Top-K set that
   holds a target fps (scoring function, budget granularity, hysteresis).
2. **Consolidation vs per-instance editing**: how Navisworks keeps 310k
   independently selectable/hideable components while batching - and how our
   `gl_BaseInstance` indirection achieves the same without vertex copies.
3. **Occlusion on modern hardware**: SIMD software rasterizer vs GPU Hi-Z vs
   two-phase conservative rasterization, combined with GPU instancing.
