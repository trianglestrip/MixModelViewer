# GPU Driven Renderer - Implementation Design

## 1. Scope and constraints

Target: 310k native FBX instances, static-dominant scene, per-instance hide /
pick / property query. OSG 3.6.x + OpenGL 4.6 core + C++20.

The key insight is that 310k instances are cheap **if they share geometry**.
FVM separates `Geometry` (unique mesh) from `Instance` (transform + material
+ visibility + property id). The GPU sees a flat array of instances and does
all culling / compaction / draw-command generation. The CPU never iterates
instances in the render loop.

## 2. Class design

```
fvm::Model                     CPU-side loaded asset
  + vector<Geometry>           unique geometry, quantized
  + vector<Instance>           transform/flags/property id
  + PropertyTable              id -> name / custom key-value

converter::FbxToFvmConverter    ufbx -> fvm::Model (TaskFlow parallel)
  + parseMeshes()
  + collectInstances()
  + buildPropertyTable()
  + quantize()

gpu::GpuResourceManager         one per OpenGL context
  + uploadGeometry()            VBO/EBO per geometry, merged buffer
  + uploadInstances()           SSBO: InstanceRecord[]
  + uploadCommands()            SSBO: DrawElementsIndirectCommand[]

gpu::CullingPipeline
  + program: cull.comp.glsl
  + uniforms: viewProj, frustum planes, lod distances
  + dispatch(instances / 128)

gpu::DrawPipeline
  + program: instance.vert / instance.frag
  + glMultiDrawElementsIndirect(...)

gpu::PickingPipeline
  + R32UI FBO + depth
  + program: pick.frag outputs uint instanceId
  + readPixels(x,y) -> InstanceId

render::GpuDrivenDrawable : osg::Drawable
  + drawImplementation(osg::RenderInfo&)
      cull -> upload dirty instance flags -> multi-draw

render::ProgressiveScheduler
  + tiles sorted by camera distance
  + per-frame budget (e.g. 8k instances)
  + activate tiles incrementally

render::PropertyQuery
  + map<InstanceId, PropertyRecord>
```

## 3. Buffer layout (std430)

### 3.1 InstanceRecord - 64 bytes, tightly packed

```cpp
struct alignas(16) InstanceRecord {
    vec4  q;          // quaternion x,y,z,w  (16B)
    vec3  t;          // translation        (12B)
    float scale;      // uniform scale       (4B)
    uint  geometryId; // index into geometry array (4B)
    uint  visible;    // 0 hidden, 1 visible (4B)
    uint  propertyId; // index into property table (4B)
    uint  tileId;     // progressive tile   (4B)
}; // 64B total
```

310k instances = 19.8 MB SSBO. Fits easily in VRAM on both target GPUs.

### 3.2 DrawElementsIndirectCommand - 20 bytes

```cpp
struct DrawElementsIndirectCommand {
    uint count;         // index count for geometry
    uint instanceCount; // written by compute shader
    uint firstIndex;    // offset into merged EBO
    uint baseVertex;    // offset into merged VBO
    uint baseInstance;  // 0
}; // 20B
```

One command per unique geometry. `glMultiDrawElementsIndirect` consumes the
whole array in one call.

### 3.3 Geometry storage

All geometries merged into:

- one VBO: `vec3 pos; vec3 normal` (24B/vertex, dequantized in vertex shader)
- one EBO: `uint32` indices
- one `GeometryRecord[]` SSBO: `{uint firstIndex; uint count; uint baseVertex;}`

Quantized data is dequantized in the vertex shader using per-geometry
min/extent uniforms stored in a UBO, avoiding CPU-side expansion.

### 3.4 Output of culling

```cpp
struct CompactInstance {
    uint instanceIndex; // into InstanceRecord[]
    uint geometryId;    // for grouping
};

// SSBO written by compute shader
CompactInstance visibleInstances[MAX_INSTANCES]; // 8B * 310k = 2.5MB
uint commandCounts[NUM_GEOMETRIES];               // atomic counters
```

The draw pass reads `visibleInstances` via a per-geometry offset buffer and
uses `gl_InstanceID` in the vertex shader to index into it.

## 4. Shaders (GLSL 4.60)

### 4.1 cull.comp.glsl

```glsl
#version 460 core
layout(local_size_x=128) in;

struct InstanceRecord {
    vec4 q; vec3 t; float scale;
    uint geometryId, visible, propertyId, tileId;
};
layout(std430, binding=0) readonly buffer Instances { InstanceRecord instances[]; };
layout(std430, binding=1) writeonly buffer Compact { uint visibleIdx[]; };
layout(std430, binding=2) buffer Counts { uint counts[]; };
layout(std430, binding=3) readonly buffer GeometryOffsets { uint geomOffset[]; };

uniform mat4 uViewProj;
uniform vec4 uFrustum[6];   // Ax+By+Cz+D >= 0 -> inside
uniform uint uActiveTileCount;
uniform uint uTileActivation[]; // 0/1

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= uint(instances.length())) return;
    InstanceRecord inst = instances[i];

    if (inst.visible == 0u) return;
    if (inst.tileId >= uActiveTileCount) return;
    if (uTileActivation[inst.tileId] == 0u) return;

    vec4 p = uViewProj * vec4(inst.t, 1.0);
    bool inside = true;
    // Sphere test with conservative radius
    for (int f=0; f<6; ++f) {
        if (dot(uFrustum[f], vec4(inst.t,1.0)) < -inst.scale*2.0) { inside=false; break; }
    }
    if (!inside) return;

    uint g = inst.geometryId;
    uint slot = atomicAdd(counts[g], 1u);
    visibleIdx[geomOffset[g] + slot] = i;
}
```

### 4.2 instance.vert

```glsl
#version 460 core
layout(location=0) in vec3 aPosQ;     // int16 quantized -> float via UBO
layout(location=1) in vec3 aNormalQ;
layout(location=0) uniform mat4 uViewProj;

struct InstanceRecord {
    vec4 q; vec3 t; float scale;
    uint geometryId, visible, propertyId, tileId;
};
layout(std430, binding=0) readonly buffer Instances { InstanceRecord instances[]; };
layout(std430, binding=1) readonly buffer Compact { uint visibleIdx[]; };
layout(std430, binding=4) readonly buffer GeomOffsets { uint geomOffset[]; };

uniform uint uGeometryId;

out vec3 vNormal;
out vec3 vWorldPos;
flat out uint vInstanceId;

mat3 quatToMat3(vec4 q) { /* standard */ }

void main() {
    uint instanceIndex = visibleIdx[geomOffset[uGeometryId] + gl_InstanceID];
    InstanceRecord inst = instances[instanceIndex];

    // dequantize using per-geometry params from UBO
    vec3 p = aPosQ * uGeomScale + uGeomMin;
    mat3 R = quatToMat3(inst.q);
    vec3 world = R * (p * inst.scale) + inst.t;
    gl_Position = uViewProj * vec4(world, 1.0);
    vNormal = R * aNormalQ;
    vWorldPos = world;
    vInstanceId = instanceIndex;
}
```

### 4.3 instance.frag

Simple Navisworks-like shading: hemispheric ambient + one directional light +
edge-enhancing normal term. No textures in first iteration.

### 4.4 pick.frag

```glsl
#version 460 core
layout(location=0) out uint oInstanceId;
flat in uint vInstanceId;
void main() { oInstanceId = vInstanceId + 1u; } // 0 = background
```

## 5. Render stages per frame

```
1. OSG update traversal
     ProgressiveScheduler::update(camera) -> activate tiles within budget
     Dirty instance flags uploaded via glBufferSubData (dirty range only)

2. Cull pass (compute)
     bind instance SSBO, compact SSBO, counts SSBO
     zero counts with glBufferSubData / glClearBufferSubData
     uniform: viewProj, frustum, active tiles
     glDispatchCompute(ceil(N/128),1,1)
     glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT)

3. Draw pass
     for each geometry: set uGeometryId and geomOffset
     glMultiDrawElementsIndirect(GL_TRIANGLES, GL_UNSIGNED_INT, 0, G, 20)
     (single call; uGeometryId can be replaced by gl_DrawID via ARB_shader_draw_parameters,
      which is core in 4.6)

4. Pick pass (on click only)
     bind R32UI FBO, render same scene with pick shader
     glReadPixels(x,y,1,1,GL_RED_INTEGER,GL_UNSIGNED_INT,&id)
     map id -> PropertyQuery

5. Overlay
     OSG HUD with frame stats, visible instance count, VRAM estimate
```

## 6. Progressive rendering

- At load time, compute a uniform grid over model bounds; assign each instance
  a `tileId`. Sort tiles by distance to initial camera.
- Maintain `activeTileCount`. Each frame, activate up to `BUDGET` instances
  worth of tiles (default 4096). Hidden until activated.
- When the camera moves significantly, re-sort tiles by distance and lower the
  activation priority of far tiles (without deactivating already-loaded ones,
  to avoid flicker).
- First frame shows only coarse tiles; full scene converges in N frames.

## 7. Memory budget estimate (310k instances)

| Buffer | Size |
|---|---|
| Instance SSBO | 19.8 MB |
| Compact index SSBO | 2.5 MB |
| Geometry VBO/EBO | depends on unique meshes; typically < 50 MB |
| Draw commands | 20 B * #geometries (< 1 MB) |
| Property table (CPU) | ~30-80 MB depending on property count |
| Total GPU | typically < 80 MB |

## 8. Implementation phases

1. FVM format extended with instance records + property table (in progress).
2. GpuResourceManager + shader compilation + culling pipeline.
3. GpuDrivenDrawable integration with OSG.
4. ProgressiveScheduler + picking + property query.
5. FBX -> FVM converter producing 310k instances from a large source FBX.
6. Benchmark: frame time p50/p95, visible instance count, VRAM/RAM, GPU util.

## 9. Implemented deviations from the original design (2026-12-02)

- **Frame loop**: instead of `render::GpuDrivenDrawable : osg::Drawable`, the
  viewer owns an explicit `clear -> cull -> draw -> swap` loop. OSG provides the
  GL 4.6 context, event queue and `GLExtensions` entry points; the scene graph
  is intentionally bypassed. This avoids OSG state interference and makes the
  benchmark deterministic.
- **Indirect draw binding**: `glMultiDrawElementsIndirect` reads commands from
  `GL_DRAW_INDIRECT_BUFFER`. The command SSBO must be bound to both
  `GL_SHADER_STORAGE_BUFFER` (for compute writes) and `GL_DRAW_INDIRECT_BUFFER`
  (for draw reads).
- **VAO required**: GL 4.6 core profile requires a bound VAO; vertex attribute
  state is baked into `UploadedBuffers::vao` at upload time.
- **Matrix convention**: matrices are column-major; view-projection is
  `proj * view` in this convention. An earlier `view * proj` order passed
  culling but drew geometry outside the viewport.
- **Command write race**: cull shader uses `atomicMax(commands[g].instanceCount,
  slot+1)`; a plain assignment after `atomicAdd(counts[g])` races when
  workgroups finish out of order.
- **Picking**: `PickTarget` owns an R32UI + depth FBO. On click the viewer
  reruns cull, renders instance IDs into the FBO and reads one pixel. Instance
  `id+1` is stored so 0 means background.
- **Progressive scheduling**: `update()` is O(tiles) (per-tile counts are
  precomputed once), not O(instances). Tiles are sorted once by camera hint.

## 10. Optimization backlog

See `docs/BENCHMARK.md` section "Optimization opportunities" for the ranked
list. Top three: compressed vertex upload with shader-side dequantization,
tile-level hierarchical culling, and async fence/PBO readback.
