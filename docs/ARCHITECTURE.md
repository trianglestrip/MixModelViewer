# GPU Driven Renderer - 实现设计

最后更新：2026-12-03，在 mmap / Taskflow / GL 侧优化之后。

## 1. 范围与约束

目标：31 万个原生 FBX 实例，以静态为主的场景，支持按实例的隐藏 /
拾取 / 属性查询。OSG 3.6.x + OpenGL 4.6 core + C++20。

核心洞察：如果 31 万个实例**共享几何体**，那么它们的开销很低。
FVM 将 `Geometry`（唯一网格）与 `Instance`（变换 + 材质
+ 可见性 + 属性 id）分离。GPU 看到的是一个扁平的实例数组，并完成
全部剔除 / 压缩 / draw command 生成。CPU 在渲染循环中从不遍历
实例。

## 2. 类设计（按实际实现）

```
fvm::Model                     CPU 侧加载的资产，内存映射
  + open(path)                 CreateFileMapping + MapViewOfFile
  + geometryView(i)            映射的 geometry 区段的视图
  + instanceData()             映射的 instance 区段的视图
  + properties()               扁平属性存储（name blob + offsets）

converter::FbxToFvmConverter    ufbx -> fvm::Model
  + parseMeshes()              ufbx 场景图 -> geometry
  + collectInstances()         Taskflow 并行，分块处理
  + buildPropertyTable()       扁平 blob + offset 表
  + quantize()                 int16 位置，oct 编码 int8 法线

converter::UfbxThreadPool      将 ufbx 的线程池桥接到 std::thread
  + initFn/runFn/waitFn/freeFn ufbx_thread_pool 接口

core::MappedFile               Windows 文件映射的 RAII 封装

gpu::UploadedBuffers           每个上下文一套 GL 缓冲
  + vao, positionVbo, normalVbo, ebo
  + instanceSsbo, compactSsbo
  + countSsbo[8], commandSsbo[8]      帧环形缓冲
  + pickCountSsbo, pickCommandSsbo    独立的拾取目标
  + geometrySsbo, geomOffsetSsbo

gpu::Pipeline                  cull / draw / pick / readback
  + resetSlot()                在一个环形槽位上重置的 compute shader
  + cull()                     cull compute shader
  + render()                   reset -> cull -> fence -> indirect draw
  + renderPick()               使用 1x1 目标的拾取变体
  + pollVisibleCount()         非阻塞 fence 回读
  + validateVisibleCounts()    一致性门禁
  + setVisible()               单 uint 的 SSBO 更新

gpu::PickTarget                1x1 R32UI + 深度 FBO
gpu::PropertyQuery             instance id -> 属性视图
gpu::ProgressiveScheduler      带每帧预算的 tile 激活
```

## 3. FVM v3 格式

### 3.1 区段目录

文件以 64 字节头开始，随后是一个由 32 字节条目组成的区段目录。
所有整数都**逐字段以小端序（little endian）序列化**；任何部分都不
依赖 C 结构体布局。

```cpp
constexpr size_t kHeaderBytes      = 64;
constexpr size_t kSectionEntryBytes = 32;
```

这是有意为之。最初实现用 `appendPod(&header)` 写头，并用相同的结构体
读回，这悄悄依赖了 `sizeof(Header) == 64`，而磁盘上的格式契约声称是 80
字节。读取端随后在写入端放置位置的 16 字节之后寻找目录，并报错
`section out of bounds`。显式序列化使得线上格式与编译器的填充
规则无关。

### 3.2 区段

| 区段 | 内容 |
|---|---|
| geometries | 每几何体的 AABB、index 范围、vertex 范围 |
| instances | `InstanceRecord[]`，每条 48 B，每个 FBX Model 节点一条 |
| positions | int16 x3，相对几何体 AABB 量化 |
| normals | oct 编码的 int8 x2 |
| indices | uint32 三角形索引 |
| properties | 扁平 name blob、key blob、value blob + offset 表 |

属性表用扁平 blob 加 offset 表替换了 31 万个
`unordered_map<string,string>`。一次查找只需两次指针解引用，并且整张
表都保存在映射文件中而不是堆上。正是这一点把 RSS 从 289 MB 降到
121 MB。

### 3.3 零拷贝契约

`Model::open` 以只读方式映射文件。`upload()` 把映射的指针直接交给
`glBufferData`，用于 position、normal、index 与 instance
数组。`glBufferData` 会立即复制，因此上传返回后即可释放映射。
加载 40.9 MB 耗时 0.2-0.7 ms。

## 4. 缓冲布局（std430）

### 4.1 InstanceRecord - 48 字节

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

该结构体与磁盘上的 instance 记录逐字节一致，因此映射的字节无需转换
即可上传。31 万实例 = 14.9 MB SSBO。

### 4.2 DrawElementsIndirectCommand - 20 字节

```cpp
struct alignas(4) DrawElementsIndirectCommand {
    uint count;         // index count for geometry
    uint instanceCount; // written by the cull shader, reset every frame
    uint firstIndex;    // offset into the merged EBO
    uint baseVertex;    // offset into the merged VBO
    uint baseInstance;  // geometry id
}; // 20B
```

每个唯一几何体一条 command；`glMultiDrawElementsIndirect` 一次调用即
可消费整个数组。`baseInstance` 携带 geometry id，顶点着色器通过
`gl_BaseInstance` 读取它。这正是能在不加 uniform 的情况下用单个
draw call 绘制数千个几何体的原因。

### 4.3 几何体存储

所有几何体合并为：

- 一个 VBO：`int16 pos x3`（6 B stride）+ `int8 oct normal x2`（2 B stride），
- 一个 EBO：`uint32` 索引，
- 一个 `GeometryRecord[]` SSBO：`{firstIndex, count, baseVertex, padding, min,
  extent}`，48 B，其中 `vec3` 成员为满足 std430 填充到 16 B。

反量化在顶点着色器中进行：

```glsl
vec3 position = geom.min + (aPositionQ + 16384.0) / 16383.0 * geom.extent;
```

> 2026-12-03 修正：旧公式 `/32767.0` 会把几何压缩进 AABB 下半区，是「面错乱」问题的根因之一。量化编码为 q = round(n*16383) - 16384，故分母应为 16383.0。

每顶点 8 B 而不是 24 B。

### 4.4 Cull 输出

```cpp
// SSBO written by the cull shader
uint visibleIndex[totalInstances];   // per-geometry compact list
uint counts[geometryCount];          // visible count per geometry
```

`visibleIndex` 是扁平 `uint` 数组，而不是结构体数组。每几何体的
偏移存放在 `geomOffsetSsbo` 中，因此顶点着色器计算
`visibleIndex[geomOffset[geometryId] + gl_InstanceID]`。

## 5. 着色器（GLSL 4.60）

### 5.1 reset.comp.glsl（本轮新增）

```glsl
struct DrawCommand { uint count, instanceCount, firstIndex, baseVertex, baseInstance; };
layout(std430, binding = 0) writeonly buffer Counts   { uint counts[]; };
layout(std430, binding = 1)          buffer Commands { DrawCommand commands[]; };

// One thread per geometry: the count array and the command array have the
// same element count, so a single index covers both.
if (i < counts.length())   counts[i] = 0u;
if (i < commands.length()) commands[i].instanceCount = 0u;
```

重置每帧都要执行，若在 CPU 侧用 `glBufferSubData` 完成，驱动会等待
仍在读取该缓冲的进行中的 draw —— 造成周期性的帧时间尖峰。在 GPU 上执行
则把重置留在命令流内部，顺序有保证。

**只有 `instanceCount` 会被重置。**其余四个 command 字段在缓冲生命周期内
不可变，因此重置不会破坏它们，也无需保留 command 缓冲的原始副本。更早的
版本把整个 command 数组按原始 `uint` 复制，并按几何体数量确定 dispatch
规模；那样只覆盖了缓冲的 1/5，并从第 13 个几何体开始留下过期的 instance
count。该回归记录在 `docs/BENCHMARK.md` 6.4。

### 5.2 cull.comp.glsl

每个实例一个线程。拒绝隐藏实例、未激活的 tile 和
视锥剔除之外的实例，然后把实例索引追加到其
几何体的压缩列表，并递增 draw command：

```glsl
uint g = inst.geometryId;
uint slot = atomicAdd(counts[g], 1u);
visibleIndex[geomOffset[g] + slot] = i;
// atomicMax avoids the write-after-write race that a plain assignment would
// have when several workgroups finish at different times.
atomicMax(commands[g].instanceCount, slot + 1u);
```

### 5.3 instance.vert.glsl

反量化压缩的顶点属性，从压缩列表读取实例并
变换：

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

## 6. 每帧渲染阶段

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

### 6.1 帧环形缓冲

Cull 输出存放在由 8 对独立的 `(count, command)` 缓冲组成的环形结构中。
Draw 消费刚写入的槽位，HUD 读取一个 fence 已经触发的槽位，即 GPU 已经
完成的那一帧。CPU 路径上的任何环节都不等待 GPU。

引入环形缓冲的原因：之前的实现只用一对缓冲，reset 必须等待进行中的
draw，HUD 回读必须等待 cull。这两处停顿合起来造成了 31 ms p99。

### 6.2 拾取 pass

拾取目标是 **1x1** R32UI FBO，而不是全尺寸 1280x720 的。投影矩阵被
斜切，使光标下的那个像素覆盖整个视口：

```cpp
// out = zoom * viewProj, with
//   x' = W * (x - cx),  y' = H * (y - cy)
// where (cx, cy) is the NDC centre of the cursor pixel.
const float zoom[16] = {
    w, 0, 0, 0,   0, h, 0, 0,   0, 0, 1, 0,   -w*cx, -h*cy, 0, 1
};
```

z/w 分量保持不变，因此深度值与主 pass 完全一致。拾取 pass 使用自己的
count 与 command 缓冲，因此点击绝不会干扰主 draw 即将消费的环形槽位。

### 6.3 一致性门禁

`Pipeline::validateVisibleCounts` 回读 counts 与 commands，并断言二者
一致，且没有几何体超出其压缩列表容量。它是 5.1 所述 reset 缺陷的回归
防线，并通过 viewer 的 `--validate` 标志暴露。

## 7. 内存预算（31 万实例）

| 缓冲 | 大小 |
|---|---|
| Instance SSBO | 14.9 MB |
| Compact index SSBO | 1.2 MB |
| Geometry VBO/EBO | 测试场景 < 1 MB；随唯一网格数量增长 |
| Draw commands（8 槽环形 + pick） | 20 B * G * 10 |
| Property table | 在映射文件内，约 12 MB |
| **实测进程 RSS 峰值** | **120.9 MB** |
| **实测 GPU 侧占用** | ~60 MB（instance + compact + 顶点数据） |

## 8. 转换管线

转换器用 Taskflow 并行化为三个相互独立、并发运行的阶段：

- 几何体提取（每网格），
- 量化（每几何体），
- instance / property 生成（按节点列表分块）。

`instances` 从单线程的 73.9 ms 降到十二线程的 32.4 ms。

ufbx 线程池适配器（`UfbxThreadPool`）让 ufbx 把同一组 worker 用于其
自身的 ASCII 数组解析。已验证开启与关闭线程池时输出逐字节一致。

## 9. 相对原始设计已实现的偏差

- **帧循环**：没有采用 `render::GpuDrivenDrawable : osg::Drawable`，
  而是 viewer 持有显式的 `clear -> cull -> draw -> swap` 循环。OSG 提供
  GL 4.6 上下文、事件队列与 `GLExtensions` 入口；场景图被有意绕开。这
  避免了 OSG 状态干扰，并使基准测试可确定。
- **Indirect draw 绑定**：`glMultiDrawElementsIndirect` 从
  `GL_DRAW_INDIRECT_BUFFER` 读取 command，而不是从通用 SSBO 绑定读取。
- **需要 VAO**：GL 4.6 core profile 要求绑定 VAO；顶点属性
  状态在上传时烘焙进 `UploadedBuffers::vao`。
- **矩阵约定**：矩阵为列主序；在该约定下 view-projection 是
  `proj * view`。更早的 `view * proj` 顺序能通过剔除测试，但把几何体
  画到了视口之外。
- **Command 写入竞争**：cull shader 使用 `atomicMax(commands[g].instanceCount,
  slot+1)`；在 `atomicAdd(counts[g])` 之后用普通赋值，在 workgroup 完成顺序
  不定时会产生竞争。
- **baseInstance 中的 geometry id**：`gl_BaseInstance` 携带 geometry id，
  而不是每 draw 的 uniform。
- **拾取**：使用斜切投影的 1x1 目标，而不是全尺寸 id
  缓冲。
- **渐进调度**：`update()` 是 O(tiles)（每 tile 的数量只预计算一次），
  而非 O(instances)。tile 按相机提示只排序一次。
- **文件格式**：区段目录逐字段序列化，而不是按结构体整体复制。
- **着色器位置**：着色器相对可执行文件解析，因此 viewer
  可从任意工作目录运行。

## 10. 优化待办

排序列表见 `docs/BENCHMARK.md` 第 8 节。最优先项：tile 级
层次化剔除、bindless 材质表，以及在目标 GPU 上重新测量所有数据。
