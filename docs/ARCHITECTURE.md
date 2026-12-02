# GPU Driven Renderer - Implementation Design

Last updated: 2026-12-03, after the mmap / Taskflow / GL-side optimisation round.

## 1. Scope and constraints

Target: 310k native FBX instances, static-dominant scene, per-instance hide /
pick / property query. OSG 3.6.x + OpenGL 4.6 core + C++20.

The key insight is that 310k instances are cheap **if they share geometry**.
FVM separates `Geometry` (unique mesh) from `Instance` (transform + material
+ visibility + property id). The GPU sees a flat array of instances and does
all culling / compaction / draw-command generation. The CPU never iterates
instances in the render loop.

## 2. Class design (as implemented)

```
fvm::Model                     CPU-side loaded asset, memory mapped
  + open(path)                 CreateFileMapping + MapViewOfFile
  + geometryView(i)            view into the mapped geometry section
  + instanceData()             view into the mapped instance section
  + properties()               flat property store (name blob + offsets)

converter::FbxToFvmConverter    ufbx -> fvm::Model
  + parseMeshes()              ufbx scene graph -> geometry
  + collectInstances()         Taskflow parallel, chunked
  + buildPropertyTable()       flat blob + offset table
  + quantize()                 int16 positions, oct int8 normals

converter::UfbxThreadPool      bridges ufbx's thread pool to std::thread
  + initFn/runFn/waitFn/freeFn ufbx_thread_pool interface

core::MappedFile               RAII wrapper around the Windows file mapping

gpu::UploadedBuffers           one set of GL buffers per context
  + vao, positionVbo, normalVbo, ebo
  + instanceSsbo, compactSsbo
  + countSsbo[8], commandSsbo[8]      frame ring
  + pickCountSsbo, pickCommandSsbo    separate pick targets
  + geometrySsbo, geomOffsetSsbo

gpu::Pipeline                  cull / draw / pick / readback
  + resetSlot()                reset compute shader on one ring slot
  + cull()                     cull compute shader
  + render()                   reset -> cull -> fence -> indirect draw
  + renderPick()               pick variant with a 1x1 target
  + pollVisibleCount()         non-blocking fence readback
  + validateVisibleCounts()    consistency gate
  + setVisible()               single-uint SSBO update

gpu::PickTarget                1x1 R32UI + depth FBO
gpu::PropertyQuery             instance id -> property view
gpu::ProgressiveScheduler      tile activation with a per-frame budget
```

## 3. FVM v3 format

### 3.1 Section directory

The file starts with a 64-byte header followed by a section directory of
32-byte entries. Every integer is serialised **field by field in little
endian**; nothing relies on the C struct layout.

```cpp
constexpr size_t kHeaderBytes      = 64;
constexpr size_t kSectionEntryBytes = 32;
```

This is deliberate. The first implementation wrote the header with
`appendPod(&header)` and read it back with the same struct, which silently
depended on `sizeof(Header) == 64` while the on-disk contract claimed 80
bytes. The reader then looked for the directory 16 bytes past where the writer
had put it and reported `section out of bounds`. Explicit serialisation makes
the wire format independent of compiler padding rules.

### 3.2 Sections

| Section | Content |
|---|---|
| geometries | per-geometry AABB, index range, vertex range |
| instances | `InstanceRecord[]`, 48 B each, one per FBX Model node |
| positions | int16 x3, quantised against the geometry AABB |
| normals | oct-encoded int8 x2 |
| indices | uint32 triangle indices |
| properties | flat name blob, key blob, value blob + offset table |

The property table replaced 310k `unordered_map<string,string>` with a flat
blob plus an offset table. A lookup is two pointer dereferences, and the
whole table stays in the mapped file instead of the heap. This is what took
RSS from 289 MB down to 121 MB.

### 3.3 Zero-copy contract

`Model::open` maps the file read-only. `upload()` hands the mapped pointers
straight to `glBufferData` for the position, normal, index and instance
arrays. `glBufferData` copies immediately, so the mapping can be released
right after the upload returns. Loading 40.9 MB takes 0.2-0.7 ms.

## 4. Buffer layout (std430)

### 4.1 InstanceRecord - 48 bytes

```cpp
struct InstanceRecord {
    vec4  q;          // quaternion x,y,z,w  (16B)
    vec3  t;          // translation        (12B)
    float scale;      // uniform scale       (4B)
    uint  geometryId; // index into geometry array (4B)
    uint  visible;    // 0 hidden, 1 visible (4B)
    uint  propertyId; // index into property table (4B)
    uint  tileId;     // progressive tile   (4B)
}; // 48B total
```

The struct is byte-identical to the on-disk instance record, so the mapped
bytes upload without a conversion pass. 310k instances = 14.9 MB SSBO.

### 4.2 DrawElementsIndirectCommand - 20 bytes

```cpp
struct alignas(4) DrawElementsIndirectCommand {
    uint count;         // index count for geometry
    uint instanceCount; // written by the cull shader, reset every frame
    uint firstIndex;    // offset into the merged EBO
    uint baseVertex;    // offset into the merged VBO
    uint baseInstance;  // geometry id
}; // 20B
```

One command per unique geometry; `glMultiDrawElementsIndirect` consumes the
whole array in one call. `baseInstance` carries the geometry id, which the
vertex shader reads through `gl_BaseInstance`. That is what allows a single
draw call for thousands of geometries without a uniform change between them.

### 4.3 Geometry storage

All geometries are merged into:

- one VBO: `int16 pos x3` (6 B stride) + `int8 oct normal x2` (2 B stride),
- one EBO: `uint32` indices,
- one `GeometryRecord[]` SSBO: `{firstIndex, count, baseVertex, padding, min,
  extent}`, 48 B with the `vec3` members padded to 16 B for std430.

Dequantisation happens in the vertex shader:

```glsl
vec3 position = geom.min + (aPositionQ + 16384.0) / 32767.0 * geom.extent;
```

8 B per vertex instead of 24 B.

### 4.4 Cull outputs

```cpp
// SSBO written by the cull shader
uint visibleIndex[totalInstances];   // per-geometry compact list
uint counts[geometryCount];          // visible count per geometry
```

`visibleIndex` is a flat `uint` array, not a struct array. The per-geometry
offset lives in `geomOffsetSsbo`, so the vertex shader computes
`visibleIndex[geomOffset[geometryId] + gl_InstanceID]`.

## 5. Shaders (GLSL 4.60)

### 5.1 reset.comp.glsl (new in this round)

```glsl
struct DrawCommand { uint count, instanceCount, firstIndex, baseVertex, baseInstance; };
layout(std430, binding = 0) writeonly buffer Counts   { uint counts[]; };
layout(std430, binding = 1)          buffer Commands { DrawCommand commands[]; };

// One thread per geometry: the count array and the command array have the
// same element count, so a single index covers both.
if (i < counts.length())   counts[i] = 0u;
if (i < commands.length()) commands[i].instanceCount = 0u;
```

The reset has to happen every frame, and doing it from the CPU with
`glBufferSubData` makes the driver wait for any in-flight draw that still
reads the buffer - a periodic frame-time spike. Doing it on the GPU keeps the
reset inside the command stream where ordering is guaranteed.

**Only `instanceCount` is reset.** The other four command fields are immutable
for the lifetime of the buffer, so the reset cannot corrupt them and no
pristine copy of the command buffer is needed. An earlier version copied the
whole command array as raw `uint`s and sized the dispatch by the geometry
count; that covered only 1/5 of the buffer and left stale instance counts from
13 geometries upward. The regression is documented in `docs/BENCHMARK.md` 6.4.

### 5.2 cull.comp.glsl

One thread per instance. Rejects hidden instances, inactive tiles and
instances outside the frustum, then appends the instance index to its
geometry's compact list and bumps the draw command:

```glsl
uint g = inst.geometryId;
uint slot = atomicAdd(counts[g], 1u);
visibleIndex[geomOffset[g] + slot] = i;
// atomicMax avoids the write-after-write race that a plain assignment would
// have when several workgroups finish at different times.
atomicMax(commands[g].instanceCount, slot + 1u);
```

### 5.3 instance.vert.glsl

Dequantises the compressed vertex attributes, reads the instance from the
compact list and transforms it:

```glsl
uint geometryId = uint(gl_BaseInstance);
uint instanceIndex = visibleIndex[geomOffset[geometryId] + uint(gl_InstanceID)];
```

### 5.4 pick.frag.glsl

```glsl
layout(location = 0) out uint oInstanceId;
flat in uint vInstanceId;
void main() { oInstanceId = vInstanceId + 1u; } // 0 = background
```

## 6. Render stages per frame

```
1. Event processing
     orbit camera, pick on click, hide/show on key

2. ProgressiveScheduler::update()
     activate tiles within the per-frame instance budget

3. Reset (compute)                        -> ring slot N
     resetSlot(countSsbo[N], commandSsbo[N])
     glDispatchCompute(ceil(G/64), 1, 1)

4. Cull (compute)                          -> ring slot N
     glDispatchCompute(ceil(I/128), 1, 1)
     glMemoryBarrier(SHADER_STORAGE | COMMAND)

5. Fence
     glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)

6. Draw
     glBindBuffer(GL_DRAW_INDIRECT_BUFFER, commandSsbo[N])
     glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, 0, G, 20)

7. HUD (once per second, non-blocking)
     pollVisibleCount(): find the newest ring slot whose fence has signalled
     and read its counts. The read cannot stall because the GPU is done with
     that buffer.

8. Swap
```

### 6.1 Frame ring

The cull outputs live in a ring of 8 independent `(count, command)` buffer
pairs. The draw consumes the slot that was just written, and the HUD reads a
slot whose fence has already signalled, i.e. a frame the GPU has finished.
Nothing on the CPU path ever waits for the GPU.

The ring exists because the previous implementation used a single buffer pair:
the reset had to wait for the in-flight draw, and the HUD readback had to wait
for the cull. Together those two stalls produced a 31 ms p99.

### 6.2 Pick pass

The pick target is a **1x1** R32UI FBO instead of a full-size 1280x720 one.
The projection matrix is skewed so the pixel under the cursor covers the whole
viewport:

```cpp
// out = zoom * viewProj, with
//   x' = W * (x - cx),  y' = H * (y - cy)
// where (cx, cy) is the NDC centre of the cursor pixel.
const float zoom[16] = {
    w, 0, 0, 0,   0, h, 0, 0,   0, 0, 1, 0,   -w*cx, -h*cy, 0, 1
};
```

The z/w components are untouched, so the depth values are identical to the
main pass. The pick pass uses its own count and command buffers, so a click
never disturbs the ring slot the main draw is about to consume.

### 6.3 Consistency gate

`Pipeline::validateVisibleCounts` reads back the counts and the commands and
asserts that they agree and that no geometry exceeds its compact-list
capacity. It is the regression net for the reset defect described in 5.1 and
is exposed through the viewer's `--validate` flag.

## 7. Memory budget (310k instances)

| Buffer | Size |
|---|---|
| Instance SSBO | 14.9 MB |
| Compact index SSBO | 1.2 MB |
| Geometry VBO/EBO | < 1 MB for the test scene; scales with unique meshes |
| Draw commands (8-slot ring + pick) | 20 B * G * 10 |
| Property table | inside the mapped file, ~12 MB |
| **Measured process RSS peak** | **120.9 MB** |
| **Measured GPU-side footprint** | ~60 MB (instance + compact + vertex data) |

## 8. Conversion pipeline

The converter is parallelised with Taskflow in three independent stages that
run concurrently:

- geometry extraction (per mesh),
- quantisation (per geometry),
- instance / property generation (chunked over the node list).

`instances` goes from 73.9 ms with one thread to 32.4 ms with twelve.

The ufbx thread pool adapter (`UfbxThreadPool`) lets ufbx use the same worker
pool for its own ASCII array parsing. It is verified to produce byte-identical
output with the pool enabled and disabled.

## 9. Implemented deviations from the original design

- **Frame loop**: instead of `render::GpuDrivenDrawable : osg::Drawable`, the
  viewer owns an explicit `clear -> cull -> draw -> swap` loop. OSG provides the
  GL 4.6 context, event queue and `GLExtensions` entry points; the scene graph
  is intentionally bypassed. This avoids OSG state interference and makes the
  benchmark deterministic.
- **Indirect draw binding**: `glMultiDrawElementsIndirect` reads commands from
  `GL_DRAW_INDIRECT_BUFFER`, not from a generic SSBO binding.
- **VAO required**: GL 4.6 core profile requires a bound VAO; vertex attribute
  state is baked into `UploadedBuffers::vao` at upload time.
- **Matrix convention**: matrices are column-major; view-projection is
  `proj * view` in this convention. An earlier `view * proj` order passed
  culling but drew geometry outside the viewport.
- **Command write race**: cull shader uses `atomicMax(commands[g].instanceCount,
  slot+1)`; a plain assignment after `atomicAdd(counts[g])` races when
  workgroups finish out of order.
- **Geometry id in baseInstance**: `gl_BaseInstance` carries the geometry id
  instead of a per-draw uniform.
- **Picking**: 1x1 target with a skewed projection instead of a full-size id
  buffer.
- **Progressive scheduling**: `update()` is O(tiles) (per-tile counts are
  precomputed once), not O(instances). Tiles are sorted once by camera hint.
- **File format**: the section directory is serialised field by field rather
  than by struct copy.
- **Shader location**: shaders are resolved relative to the executable, so the
  viewer runs from any working directory.

## 10. Optimisation backlog

See `docs/BENCHMARK.md` section 8 for the ranked list. Top items: tile-level
hierarchical culling, a bindless material table, and re-measuring everything on
the target GPUs.
