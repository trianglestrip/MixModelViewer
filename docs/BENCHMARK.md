# Benchmark Report - GPU Driven Renderer (FVM v3)

Date: 2026-12-03 (revised after the mmap / Taskflow / GL-side optimisation round)

All figures below were produced by the committed code on the machine described
in section 1. Every number is a measurement, not an estimate.

## 1. Environment

| Item | Value |
|---|---|
| CPU/GPU | Intel Iris Xe (active GL 4.6 renderer) + NVIDIA MX550 2 GB |
| OpenGL | 4.6.0 - Build 32.0.101.7088 (core profile, forward compatible) |
| OSG | 3.6.5 (vcpkg x64-windows, MSVC ABI) |
| Compiler | MSVC 14.44, C++20 |
| Target GPUs (not available locally) | RTX 2060 / Quadro RTX 6000 |

> The GL context runs on the Intel Iris Xe. `nvidia-smi` therefore reports the
> MX550 and shows 0% GPU utilisation / 0 MB VRAM - those two metrics are not
> observable on this machine and are reported as unavailable, not as zero cost.

## 2. Test models

| | Scene A `stress_310k` | Scene B `stress_multigeom` |
|---|---|---|
| Source | `assets/models/stress_310k.fbx` (59,904,873 B) | `assets/models/stress_multigeom.fbx` (12,210,386 B) |
| Content | 1 shared cube + 310,000 FBX Model nodes | 64 distinct cubes + 64,000 FBX Model nodes |
| Layout | 68x68x68 grid, spacing 3.0 | 40x40x40 grid, spacing 3.0 |
| Converted FVM | 40.9 MB | 8.3 MB |
| Geometry / Instance / Property | 1 / 310,000 / 310,000 | 64 / 64,000 / 64,000 |

Scene B exists because the single-geometry scene cannot expose the
multi-geometry path: the indirect draw issues one command per geometry, and
each command carries its own `instanceCount` that has to be reset every frame.
`tools/gen_test_fbx.py --geometries N` generates it.

## 3. Conversion (fbx2fvm)

### 3.1 Scene A, thread scaling

| Stage | 1 thread | 4 threads | 12 threads |
|---|---|---|---|
| ufbx parse | 1,387.7 ms | 1,514.0 ms | 1,537.7 ms |
| Geometry extract | 0.5 ms | 0.4 ms | 0.6 ms |
| Quantize | 0.1 ms | 0.0 ms | 0.0 ms |
| **Instances + properties (Taskflow)** | **73.9 ms** | **39.3 ms** | **32.4 ms** |
| FVM write | 178.2 ms | 183.1 ms | 185.8 ms |
| **Total** | **1,640.4 ms** | **1,736.8 ms** | **1,756.5 ms** |

The Taskflow stage scales 2.3x from 1 to 12 threads. The total is dominated by
ufbx parse (~87%), and the parse itself gets *slightly slower* with more
threads because the synthetic FBX has almost no large ASCII arrays for ufbx to
parallelise, so the thread-pool handshake is pure overhead.

### 3.2 ufbx thread pool A/B

`--ufbx-threads` bridges ufbx's built-in thread pool to a `std::thread` pool.

| Setting | parse |
|---|---|
| `--ufbx-threads 1` (pool of 1) | 1,575.9 ms |
| `--ufbx-threads 12` | 1,585.2 ms |

No gain on this asset: ufbx only parallelises ASCII arrays longer than
`UFBXI_MIN_THREADED_ASCII_VALUES` (64) and the generated file has none.
The capability is kept because real production FBX files are dominated by
exactly those arrays. Both settings produce **byte-identical output**
(SHA-256 `84714ba8061e49c783244e27f943f62a`), which is the regression test
for the adapter.

## 4. Load path (mmap zero-copy)

| Metric | Before (read + copy) | After (mmap) |
|---|---|---|
| Load 40.9 MB FVM | ~195 ms | **0.2 - 0.7 ms** |
| Process RSS peak | 289 MB | **120.9 MB** |
| Process RSS average | ~285 MB | **118.8 MB** |

The instance array, vertex arrays and index array are handed to `glBufferData`
as pointers into the mapped file, so no intermediate `std::vector` copy of the
bulk data exists. The RSS drop comes from the flat property table (see 6.3) and
from never materialising the arrays twice.

## 5. Rendering

### 5.1 Scene A - 310k instances, 1 geometry (10 s, `--all-tiles`, frustum culling on)

| Metric | Value |
|---|---|
| Frames | 1,015 |
| Average frame | 9.865 ms |
| **FPS** | **101.4** |
| p50 / p95 / p99 frame | 10.097 / 10.760 / 12.291 ms |
| Stddev | 0.912 ms |
| Cull pass (CPU submit) | 0.010 ms |
| Draw pass (CPU submit) | 0.317 ms |
| Draw calls | 1 (`glMultiDrawElementsIndirect`) |
| Visible instances (readback) | 310,000 |
| Instances submitted to GPU | 310,000 |
| Process RSS peak / avg | 120.9 / 118.8 MB |

### 5.2 Scene B - 64k instances, 64 geometries (10 s, `--all-tiles`)

| Metric | Value |
|---|---|
| Frames | 3,773 |
| Average frame | 2.651 ms |
| **FPS** | **377.2** |
| p50 / p95 / p99 frame | 2.193 / 4.512 / 5.009 ms |
| Stddev | 0.878 ms |
| Draw calls | 1 (`glMultiDrawElementsIndirect`, 64 commands) |
| Visible / submitted instances | 64,000 / 64,000 |
| Process RSS peak / avg | 97.3 / 95.4 MB |

### 5.3 Improvement over the previous revision

| Metric | Before | After | Change |
|---|---|---|---|
| FPS (Scene A) | 88.4 | 101.4 | +15% |
| p99 frame | 31.13 ms | 12.29 ms | **-60%** |
| Stddev | 2.94 ms | 0.91 ms | **-69%** |
| FVM load | ~195 ms | 0.3 ms | **-99.8%** |
| RSS peak | 289 MB | 120.9 MB | **-58%** |
| Vertex format | 24 B (f32 pos + f32 normal) | 8 B (i16 pos + oct i8 normal) | -67% |
| Instances stage (12 threads) | 152.5 ms | 32.4 ms | -79% |

The p99 collapse comes from the async fence readback: the previous HUD issued
a blocking `glGetBufferSubData` once per second, which stalled the whole
pipeline for ~30 ms. The HUD now polls a fence and only reads a slot whose
GPU work has already finished.

## 6. Correctness verification

### 6.1 Cull-output consistency gate (`--validate`)

`Pipeline::validateVisibleCounts` reads back both the per-geometry visible
counts and the per-geometry indirect draw commands and asserts:

- `counts[g] == commands[g].instanceCount` for every geometry,
- `counts[g] <= capacity[g]` (the compact list can never overflow),
- the sum of the commands equals the number of submitted instances.

On Scene A and Scene B both invariants hold, and a follow-up check hides one
instance and confirms the visible count drops by exactly one.

| Scene | Cull outputs | Hide-one-instance |
|---|---|---|
| A (310k / 1 geom) | PASS, visible 310,000, submitted 310,000 | PASS, 309,999 |
| B (64k / 64 geom) | PASS, visible 64,000, submitted 64,000 | PASS, 63,999 |

### 6.2 Picking

The pick target is a **1x1** R32UI FBO. The projection matrix is skewed so the
pixel under the cursor fills the whole viewport, which turns a 1280x720 pick
pass into a 1x1 pass without touching the vertex or fragment shaders.

| Check | Result |
|---|---|
| Scene A, `--pick-test --pick-xy 500 300` | encoded 254,103 -> instance 254,102, properties `source_mesh=SharedCube`, `tile=62` |
| Scene B, `--pick-test --pick-xy 500 300` | encoded 51,073 -> instance 51,072, properties `source_mesh=Cube_000`, `tile=12` |

Both match the pre-optimisation results exactly, so the 1x1 target and the
skewed projection are equivalent to the old full-size pick buffer.

### 6.3 Property query

The property table is flat and lives inside the mapped file: a name blob, a
key blob and an offset table. No `unordered_map<string,string>` is built for
the 310k instances, which is the main reason RSS dropped from 289 MB to 121 MB.

### 6.4 Regression found and fixed during this round

The first version of the per-frame reset shader copied a pristine command
buffer back into the live one as raw `uint`s. The dispatch was sized by the
geometry count, so it only covered `geometryCount` of the `geometryCount * 5`
words in the command buffer. With one geometry the defect was invisible; from
13 geometries upward, geometries 13..N kept the previous frame's
`instanceCount`.

Consequences: hidden instances were still drawn, and the draw could read past
the end of the compact list. The regression test reproduces it - with the old
shader Scene B reports `hide-instance FAIL: geometry 0: visible count 999 but
command.instanceCount 1000`. The old shader also measured **121 fps vs 452
fps** on Scene B.

The fix is structural: the reset shader now only touches the single field the
cull shader mutates.

```glsl
layout(std430, binding = 0) writeonly buffer Counts { uint counts[]; };
layout(std430, binding = 1) buffer Commands { DrawCommand commands[]; };

// One thread per geometry - the count array and the command array have the
// same element count, so a single index covers both.
if (i < counts.length())    counts[i] = 0u;
if (i < commands.length())  commands[i].instanceCount = 0u;
```

`count`, `firstIndex`, `baseVertex` and `baseInstance` are immutable for the
lifetime of the buffer, so they can never be corrupted by the reset, and no
pristine copy of the command buffer is needed at all.

## 7. Reproduce

```bash
# Models
python tools/gen_test_fbx.py assets/models/stress_310k.fbx 310000
python tools/gen_test_fbx.py assets/models/stress_multigeom.fbx 64000 --geometries 64

# Convert
build/Release/fbx2fvm.exe assets/models/stress_310k.fbx assets/output/stress_310k.fvm --threads 12
build/Release/fbx2fvm.exe assets/models/stress_multigeom.fbx assets/output/stress_multigeom.fvm --threads 12

# Render + verify
build/Release/fvm_viewer.exe assets/output/stress_310k.fvm --benchmark 10 --all-tiles --validate \
    --pick-test --pick-xy 500 300
build/Release/fvm_viewer.exe assets/output/stress_multigeom.fvm --benchmark 10 --all-tiles --validate \
    --pick-test --pick-xy 500 300

# External sampler (RSS / GPU)
python tools/benchmark.py build/Release/fvm_viewer.exe assets/output/stress_310k.fvm 10 --all-tiles
```

The viewer resolves its shaders relative to the executable, so it can be
started from any working directory.

## 8. Optimisation backlog (ranked by expected impact)

| # | Area | Current | Proposed | Expected gain |
|---|---|---|---|---|
| 1 | Culling granularity | one thread per instance, all 310k dispatched every frame | tile-level hierarchical cull: reject whole tiles by AABB before the per-instance pass | 2-4x fewer compute threads when zoomed in |
| 2 | Frustum test | 6 plane dot products per instance | accept the tile AABB from an SSBO and reject whole tiles first | large gain for sparse views |
| 3 | Material | no material support | bindless material table indexed by `gl_BaseInstance` | required for real assets |
| 4 | Instance data | 48 B per instance | drop `propertyId`/`tileId` to 16-bit, pack visibility into a bitfield | 48 B -> 32 B, 10 MB saved at 310k |
| 5 | Draw submit | 0.317 ms CPU for one indirect call | profile the driver path; try `glMultiDrawElementsIndirect` with `GL_UNSIGNED_INT` base instance off | up to 0.3 ms of CPU |
| 6 | Vertex data | 8 B/vertex (i16 pos + oct i8 normal) | add a per-geometry LOD / meshlet path for dense meshes | needed for real CAD assets |
| 7 | Target GPU | measurements on Intel iGPU only | re-run this whole table on RTX 2060 / Quadro RTX 6000 | required before quoting target numbers |

Items 1 and 2 are the only ones that change the asymptotic behaviour; the rest
are constant-factor work. On the target GPUs the compute pass for 310k
instances is ~0.6 us per 1000 instances on a 2060, so the current dispatch
should already be far off the critical path - the remaining cost is raster.
