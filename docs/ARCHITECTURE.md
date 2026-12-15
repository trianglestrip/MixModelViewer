# FVM 渲染器 - 现行实现（单一事实源）

最后更新：2026-12-06（第 38 轮后；调度文档已于 2026-12-08 整理）。本文只描述**当前代码如何工作**；
历史测量与逐轮证据见 `BENCHMARK.md`，差距与优先级见 `PARITY_ROADMAP.md`，
调度（优先级/预算/cost cap/驱逐、对照 Navisworks）详见 `SCHEDULING.md`，
外部资料见 `NAVISWORKS_*.md`。若本文与代码冲突，以 `src/` 与 `shaders/` 为准。

## 1. 范围与核心设计

目标：31 万原生 FBX 实例、以静态为主的场景，支持逐实例隐藏 / 拾取 /
属性查询、渐进流式显示，并以低 RAM/VRAM 保持 Navisworks 级显示质量。
技术栈：C++20 + OSG 3.6.5 上下文/事件 + OpenGL 4.6 core + ufbx + Taskflow。

核心洞察：实例**共享几何体**。FVM 把 `Geometry`（唯一网格，8 B/顶点）
与 `Instance`（48 B 变换 + 颜色 + 可见性 + 属性 id + tile id）分离；
GPU 每帧完成可见性剔除、compact 列表与 indirect 命令生成，
CPU 渲染循环从不遍历实例。OSG 只负责窗口、GL 4.6 上下文与事件，
场景图被有意绕过。

```
FBX --fbx2fvm--> FVM v3 --mmap--> viewer
                                  |-- reset/cull compute --> compact lists + MDI commands
                                  |-- Hi-Z max-depth pyramid --> next-frame tile occlusion
                                  |-- 8-slot ring + fences --> HUD/telemetry/scheduler hints
                                  |-- ProgressiveScheduler --> activation mask
                                  '-- BudgetController --> per-frame streaming budget
```

## 2. 模块与类

| 模块 | 职责 |
|---|---|
| `fvm::Model` / `core::MappedFile` | 只读 mmap；几何/实例/属性/颜色/tile/proxy 全是映射视图；零中间拷贝。 |
| `converter`（`fbx2fvm`） | ufbx 解析 → 网格整形 → 量化 → 几何去重 → 实例/属性构建 → 物理 Cell + Morton 分桶 → tile/代理盒 → 属性重排 → FVM v3 写出。 |
| `gpu::UploadedBuffers` / `upload()` | 每上下文一套 GL 缓冲；映射指针直接交给 `glBufferData`；精确统计 `glBufferBytes`。 |
| `gpu::Pipeline` | reset / 两阶段剔除 / Hi-Z / 主 MDI / 代理 MDI / 1x1 pick / fence 轮询 / 校验。 |
| `gpu::ProgressiveScheduler` | 优先级排序、两趟预算遍历、静止回填、活跃集驱逐、遮挡排序提示。 |
| `gpu::PropertyQuery` | 扁平属性表查找；两次指针解引用，无 per-instance hash map。 |
| `gpu::PickTarget` | 1x1 R32UI 颜色 + 24 位深度 FBO。 |
| `viewer::FeatureConfig` (`features.h`) | X-macro `FVM_VIEWER_FEATURES` 是全部优化开关的唯一来源。 |
| `viewer::FeatureBus` (`feature_bus.h`) | `fvm::Signal` 事件总线；生产者只 emit，模块不互相持有指针。 |
| `viewer::BudgetController` | GPU-draw 中位数 AIMD、target-fps 死区、交互钳制、瞬移突发、固定预算。 |
| `viewer::ScheduleTelemetry` | `[sched]` / `[hiz]` / `[lod]` 输出；只接收数值快照。 |
| `core::profile` / `core::signals` | RAII 计时段 + 线程安全聚合；轻量 signal/slot（RAII Connection）。 |
| `fbx_viewer` | 对照基线：ufbx 直接解析、float32 世界空间烘焙、每实例一条 MDI，无剔除/去重。 |

## 3. FVM v3 格式

### 3.1 头与区段目录

- 64 字节头：magic `'FVM3'`、version 3、flags、counts、场景 min/max、
  section directory offset。
- 每目录项 32 字节；所有整数**逐字段小端序序列化**，从不按结构体整体
  拷贝，因此线上格式不依赖编译器 padding。
- 区段目录之后依次是各 bulk 数组；每段固定 stride，可直接映射并上传。

### 3.2 区段

| kind | 区段 | 内容 |
|---|---|---|
| 1 | GeometryTable | 每几何体 AABB、index/vertex 范围 |
| 2 | Positions | `int16 x3`，相对几何 AABB 量化 |
| 3 | Normals | oct 编码 `int8 x2` |
| 4 | Indices | `uint32` 三角形索引 |
| 5 | Instances | `InstanceRecord[]`，48 B/实例 |
| 6 | PropertyNames | 每属性名称 offset/length |
| 7 | PropertyRanges | 每属性 valueCount/valueOffset |
| 8 | PropertyValues | 每值 key/value 的 offset/length |
| 9 | Strings | 名称/键/值字符串池 |
| 10 | TileTable | `TileRecord[]`，48 B/tile，空间 tile 表 |
| 11 | InstanceColor | RGBA8/实例，4 B，可选 |
| 12 | OcclusionProxy | 每 tile 8 个 `ProxyBox`，32 B/个，可选 |
| 13 | EdgeIndices | 特征边 `uint32` 顶点索引对（局部），按几何拼接；区间在 GeometryEntry.pad0/pad1，可选 |

Header flags：`kFlagWindingUnified`（绕序已统一，可开启背面剔除）、
`kFlagHasMirrored`（含镜像实例，屏幕绕序翻转，必须关闭背面剔除）、
`kFlagHasColors`（存在颜色段）。旧文件缺 section 10/11/12/13 时对应能力
自动回退：无 tile 表 → legacy 逐实例剔除；无颜色 → 统一默认色；
无代理盒 → Hi-Z 使用 tile AABB；无边表 → `--edges` 为 no-op。颜色段
尺寸与实例数不匹配按“缺失”处理，不拒绝加载。

### 3.3 零拷贝契约

`Model::open` 以只读方式 mmap。`upload()` 把 positions/normals/indices/
instances/colors 的映射指针直接交给 `glBufferData`（立即复制），
加载 40.9 MB FVM 实测 0.2–0.7 ms（`BENCHMARK §4`）。属性 blob 常驻映射
文件，不构建 `unordered_map`，这是 RSS 从 289 MB 降到 120.9 MB 的主因。

## 4. GPU 数据布局

### 4.1 InstanceRecord —— 48 B

```cpp
struct InstanceRecord {
    vec4  q;          // quaternion x,y,z,w  16B
    vec3  t;          // translation         12B
    float scale;      // uniform scale        4B
    uint  geometryId; // 几何 id              4B
    uint  visible;    // 0 隐藏 / 1 可见      4B
    uint  propertyId; // 扁平属性索引         4B
    uint  tileId;     // 空间 tile 索引       4B
}; // 48B，与磁盘记录逐字节一致
```

### 4.2 DrawElementsIndirectCommand —— 20 B

```cpp
struct alignas(4) DrawElementsIndirectCommand {
    uint count;         // 索引数
    uint instanceCount; // cull 写，reset 每帧清零
    uint firstIndex;    // 合并 EBO 偏移
    uint baseVertex;    // 合并 VBO 偏移
    uint baseInstance;  // 普通命令 = geometry id
};
```

每唯一几何体一条命令，`glMultiDrawElementsIndirect` 一次消费全部。
`baseInstance` 携带 geometry id，顶点着色器用 `gl_BaseInstance` 读取。
命令数组每槽比几何数**多一条**：索引 `geometryCount` 是代理命令
（`count=36`、`baseInstance=0`），只在交互 LOD 代理帧通过 MDI 字节偏移
单独提交（见 §8.3）。

### 4.3 几何存储与反量化

所有几何体合并为一个 int16 位置 VBO（6 B stride）+ int8 oct 法线 VBO
（2 B stride）+ uint32 EBO；`GeometryRecord` 48 B：
`{firstIndex, count, baseVertex, padding, vec4 min, vec4 extent}`。
顶点着色器反量化：

```glsl
vec3 position = geom.min + (aPositionQ + 16384.0) / 16383.0 * geom.extent;
vec3 normal   = octDecode(aNormalQ / 127.0);
vec3 world    = quatToMat3(inst.q) * (position * inst.scale) + inst.t;
```

编码为 `q = round(n * 16383) - 16384`（q ∈ [-16384, -1]），故分母必须是
16383；旧 `/32767` 把几何压进 AABB 下半区，是历史“面错乱”根因之一
（`BENCHMARK §6.4`）。每顶点 8 B，而非 float32 的 24 B。

### 4.4 Cull 输出与绑定

| 缓冲 | 内容 |
|---|---|
| Instances (binding 0) | `InstanceRecord[N]` |
| Compact (1) | `visibleIndex[]`，每几何连续区段，总容量 N |
| Counts (2) | `uint[G]`，每几何可见数 |
| GeomOffsets (3) | `uint[G]`，每几何在 compact 中的起始偏移 |
| Commands (4) | `DrawCommand[G+1]`，尾部为代理命令 |
| Tiles (5 / tile pass 0) | `TileRecord[T]` |
| TileVisible (6) | `uint[T]`，本帧 tile 可见标志 |
| Colors (7) | `uint[N]` RGBA8；无颜色时 1 条哑元 |
| TileActivation (8) | `uint[max(T, maxTileId+1)]`，逐帧上传 |
| LodCounts (9) | `uint[G]`，LOD 分类计数，逐帧清零 |
| ProxyList (10) | `uint[N+1]`，元素 0 为计数，其余为实例索引 |
| Selection (11) | `uint[N]` per-instance 选中掩码；变化时整块上传，cull/draw 共用 |

激活 SSBO 按 `max(1, tileCount, maxTileId+1)` 分配：legacy 文件没有
tile 表，但 cull 旧路径仍按 `inst.tileId` 索引激活数组；只按 `tileCount`
分配会让每帧 `glBufferSubData` 触发 `GL_INVALID_BUFFER_SIZE`，全场景
静默 visible=0。该修复见第 27 轮（`BENCHMARK §34`）。

### 4.5 Tile 与遮挡代理

`TileRecord` 48 B：`vec4 minAabb, vec4 maxAabb, u32 instanceOffset,
u32 instanceCount, 2 x pad`。转换器保证 tile 是**固定大小连续区间**，
实例数、偏移可由 `tile * tileSize` 算术得到，cull 不加载 tile 记录。
AABB 已按每个成员实例的世界空间包围球扩张，因此平面测试失败即保证
tile 内无可见几何。

`ProxyBox` 32 B（`vec4 min / vec4 max`），每 tile 8 个（2×2×2 平移划分）。
空 cell 保持 `min > max` 由 Hi-Z 跳过；一个非空代理可见则整个 tile 保留，
全部被遮才剔除。旧文件无该段时回退到 tile AABB。

## 5. 着色器清单（GLSL 4.60）

| 文件 | 程序 | 作用 |
|---|---|---|
| `reset.comp.glsl` | reset | 清零 counts、commands.instanceCount、tileVisible、lodCounts、proxy[0]；local 64。 |
| `tile_cull.comp.glsl` | tileCull | phase 1：每 tile 线程，p-vertex 视锥测试写 tileVisible；local 64。 |
| `cull.comp.glsl` | cull | phase 2：逐实例可见性/视锥/激活/LOD/隔离路由与 compact 追加；local 128。 |
| `hiz_init.comp.glsl` | hizInit | 深度拷贝纹理 → R32F 金字塔 level 0；8×8。 |
| `hiz_reduce.comp.glsl` | hizReduce | 逐级 2×2 **max** 归约；8×8。 |
| `hiz_test.comp.glsl` | hizTest | phase 1.5：tile/代理盒投影 + 3×3 texel 最大深度测试；local 64。 |
| `instance.vert.glsl` | draw / pick | 反量化、实例变换、逐实例颜色；普通/代理两条实例解析路径。 |
| `instance.frag.glsl` | draw / direct | PBR：GGX + Schlick Fresnel + Smith + 半球环境光 + rim + ACES + gamma；按选中掩码 tint；Mono/Edge 模式分支。 |
| `pick.frag.glsl` | pick | 输出 `instanceId + 1` 到 R32UI；0 = 背景。 |
| `ssao.comp.glsl` | ssao | 深度重建世界坐标/法线，8 样本半球遮蔽写 R8 AO；8×8。 |
| `ssao_quad.vert.glsl` | ssaoQuad | 全屏三角形。 |
| `ssao_quad.frag.glsl` | ssaoQuad | 以 `DST_COLOR/ ZERO` 把 AO 乘到帧缓冲。 |
| `direct.vert.glsl` | fbx_viewer | 基线路径：float32 世界空间顶点 + 每实例命令。 |

显示模式（`DisplayMode`）与特征边是输出端状态：线框用 `glPolygonMode` 包住主 pass；Mono 在 fragment 用中性 albedo；特征边在主 MDI 后追加 `GL_LINES`（独立 edge VAO，深度写入关闭、polygon offset），默认关。MSAA 走窗口像素格式 resolve；MSAA 活跃时强制关闭 Hi-Z 与 frame-hash（`BENCHMARK §41`）。

### 5.1 reset

每帧执行，只改 cull 会写的字段：`counts[i]`、`commands[i].instanceCount`、
`tileVisible[i]`、`lodCounts[i]`、`proxy[0]`。其余命令字段不可变，
无需保留原始副本。CPU 侧 `glBufferSubData` 重置会等待仍在读取该
缓冲的 draw，造成周期性尖峰；GPU 重置留在命令流内，顺序有保证。
派发覆盖项数 = `max(geometryCount + 1, tileCount)`（至少 1，按 64 线程
工作组向上取整），其中 `+1` 覆盖尾部代理命令的 `instanceCount`。

### 5.2 两阶段 cull

- Phase 1（`tile_cull` 或 Hi-Z 测试）：每 tile 一个线程。p-vertex
  平面-AABB 测试写 `tileVisible[t]`。CPU 证明场景 AABB 整体在视锥内时
  可整段跳过（`uAllVisible`）；Hi-Z 可用时**不得**跳过，否则相机在模型
  内部时遮挡会静默关闭。
- Phase 2（`cull`）：有 tile 表时 `tileCount * ceil(tileSize/128)` 个
  工作组，每组 128 实例，地址纯算术推导；不可见/未激活 tile 在触碰
  实例前早退（`uAllVisible` 时跳读 tileVisible，省依赖加载）。
  legacy 文件退回逐实例线程路径，按 `inst.tileId` 查激活。
- 实例视锥测试用**变换后的世界包围球**：center =
  `R*(geom.min+geom.extent/2)*scale + t`，radius =
  `0.5*|geom.extent|*|scale|`（几何记录 binding 7；draw 程序为 5）。
  不得用实例平移点 ± 2*scale 近似——IFC 资产的几何局部系可远离对象
  原点（第 28 轮，BENCHMARK §35）。
- 追加：`atomicAdd(counts[g])` 取 slot，写 compact；`atomicMax(
  commands[g].instanceCount, slot+1)` 避免工作组完成顺序竞争。
- LOD 分流：`px = scale * pixelScale / |worldCenter - eye|`（当
  `uLodPx > 0`），低于阈值时先计 `lodCounts[g]`；若本帧代理路径激活
  （`uProxyCmdIndex != 0xFFFFFFFF`），改为追加共享代理列表并
  `atomicMax(commands[proxyCmd].instanceCount, slot+1)` 后返回，
  不再进入几何 compact 列表。

### 5.3 顶点与片元

`instance.vert.glsl` 两条路径：

- 全量：`geometryId = gl_BaseInstance`，实例索引来自
  `visibleIndex[geomOffset[geometryId] + gl_InstanceID]`。
- 代理：`uProxyDraw >= 0`，实例索引来自 `proxy[1 + gl_InstanceID]`；
  几何记录仍由 `inst.geometryId` 取得。代理立方体角点按模型同编码，
  对任意几何 AABB 帧解码即为该几何包围盒角点。
- 颜色：`uHasColors` 时读 `instanceColors[instanceIndex]`（RGBA8），
  顶点着色器做精确 sRGB→线性；无颜色段使用历史默认色
  `(0.62, 0.70, 0.80, 1.0)`。

`instance.frag.glsl`：单主光 GGX 直接光 + `(1-F)(1-metal)` 漫反射 +
半球环境光 + Fresnel rim；ACES Narkowicz 映射；精确 linear→sRGB。
`gl_FrontFacing` 翻转法线做双面光照兜底；选中掩码（binding 11，按
`instanceIndex` 读取）命中时向橙色 `(1, 0.65, 0.15)` 混合 65%；Mono 模式
用中性灰 albedo 替换材质色。透明度为近似 alpha 混合（`SRC_ALPHA,
ONE_MINUS_SRC_ALPHA`），深度写入保持，无排序。

### 5.4 Hi-Z

`updateHiZ()` 在每帧场景绘制后、swap 前执行：

1. `glBlitFramebuffer` 把默认帧缓冲深度复制到 `GL_DEPTH_COMPONENT24`
   纹理（格式兼容性最好）。
2. `hiz_init` 把深度写入 R32F level 0（深度格式不能做 image unit）。
3. `hiz_reduce` 逐级取 2×2 **max**，最多 8 级（覆盖 8K 宽视口）。
4. 下一帧 cull 的 phase 1.5 逐 tile/代理盒：8 角投影取屏幕矩形与最近
   `zMin`；按矩形大小选 mip；对 `t0..t1` 范围做 3×3 texelFetch 取
   最大深度；`zMin <= farthest + 1e-6` 才可见。矩形跨度超过 2 texel
   间隔时保守返回可见；相机跨平面（`w <= 0`）也保留。
5. 金字塔只在相机未移动时使用（与构建 eye 比较，平方距离 ≤ 1e-8）；
   移动/未就绪自动回退纯视锥 tile pass。过期金字塔会把当前可见 tile
   永久挖洞，因为被挖掉的 tile 不改变深度缓冲，无法自愈。

## 6. 转换管线（fbx2fvm）

```mermaid
flowchart LR
    parse["ufbx 解析"] --> extract["几何抽取 + 网格整形"]
    extract --> quant["量化 int16 位置 / oct int8 法线"]
    quant --> dedup["几何去重<br/>内容哈希 + 逐字节比较"]
    dedup --> inst["实例 / 属性 / 颜色并行构建"]
    inst --> grid["物理 Cell 网格<br/>按场景体积反推 cell"]
    grid --> morton["Morton 编码 + 并行排序"]
    morton --> tile["tile 表 + AABB + 代理盒"]
    tile --> prop["tile 内几何分组<br/>属性 blob 重排"]
    prop --> write["FVM v3 分段写出"]
```

阶段与事实：

1. **解析**：ufbx（可选 `UfbxThreadPool` 桥接 std::thread）。解析通常
   占转换时间 >80%；合成资产无线程池收益，输出逐字节一致。
2. **抽取 + 网格整形**：按 corner 空间正确取索引；逐三角形剔除零面积
   退化（相对最长边 epsilon），按着色法线统一绕序；统计
   `degenerate/flipped`，写 header `kFlagWindingUnified`，有镜像实例时
   追加 `kFlagHasMirrored`。
3. **量化**：每几何 AABB 内 int16 位置、oct int8 法线；Taskflow 按 mesh
   并行。
4. **几何去重**：FNV-1a 哈希 positions/normals/indices + 量化帧
   min/extent 分桶，桶内逐字节精确比较；合并重复网格为单一 geometryId。
   `--no-dedup` 保留恒等路径。实测 stress_multigeom 64 → 8 几何
   （`BENCHMARK §15`）。
5. **实例/属性/颜色构建**：按节点 chunk 并行收集实例源（变换四元数、
   均匀 scale、镜像折叠、首材质颜色）；再按 16k chunk 并行写实例与扁平
   属性表（source_mesh / tile / color）；chunk 归并按序合并，输出与
   串行版逐元素同序。
6. **物理 Cell 分桶**：cell 尺寸由场景体积 / 目标 tile 数反推，
   轴分辨率正比物理长度（`--tile-size` 默认 1024，`auto` 目标 ~8192
   tile、2 的幂夹在 [16,4096]）；per-axis-bit Morton 编码后并行 pdqsort。
   `--legacy-morton` 保留归一化 21 bit 旧路径供 A/B。
7. **tile 表 / 代理盒**：排序结果切固定大小连续 tile；AABB 按成员世界
   包围球扩张；每 tile 2×2×2 划分生成 8 个代理盒；tile 内按 geometryId
   稳定排序，使 phase 2 原子集中到单一计数器。
8. **属性重排 / 写出**：属性 blob 随实例重排，`propertyId` 重写为最终
   位置；逐实例自检 `source_mesh` 与几何名一致，不匹配即 exit 4。
   `--tile-size 0` 写旧式索引桶且无 tile 表，viewer 走 legacy 剔除。

## 7. 帧循环

```mermaid
flowchart TD
    events["事件处理<br/>CPU"] --> camera["相机矩阵 + 视锥<br/>CPU"]
    camera --> schedCfg["调度配置<br/>setViewProjection / backfill / LOD 开关<br/>CPU"]
    schedCfg --> maskPoll["tileVisible 环轮询<br/>CPU 非阻塞"]
    maskPoll --> schedUpdate["ProgressiveScheduler.update<br/>CPU"]
    schedUpdate --> clear["清屏<br/>CPU"]
    clear --> reset["reset 派发<br/>GPU compute"]
    reset --> cull["两阶段剔除<br/>GPU compute"]
    cull --> draw["主 MDI 绘制<br/>GPU 光栅"]
    draw --> proxy["代理 MDI 可选<br/>GPU 光栅"]
    proxy --> hiz["Hi-Z 深度拷贝 + 最大金字塔<br/>GPU"]
    hiz --> polls["counts / GPU 计时轮询<br/>CPU 非阻塞"]
    polls --> budget["BudgetController.update<br/>CPU"]
    budget --> hud["ImGui HUD<br/>CPU + GPU"]
    hud --> swap["swapBuffers<br/>CPU 等待合成器"]
```

当前顺序（`ViewerApp::initialize()` 之后的 `ViewerApp::run()`，`src/viewer/main.cpp`）：

1. 处理 OSG 事件；输入只刷新 `lastInputTime`。
2. `gc->makeCurrent()`；在安全点消费 HUD 延迟加载请求（先显示一帧
   loading 提示，下一帧同步上传）。
3. 可选 `--motion-test` 脚本驱动相机；脚本运动也算输入。
4. 计算 view/proj/viewProj 与 6 平面视锥；near =
   `max(0.05, orbitDistance * 0.01)`，far = `max(radius * 20, 100)`。
5. 眼位跳变超过半径平方 1/4 时 emit `cameraJump`（触发瞬移突发）。
6. `scheduler->setViewProjection(viewProj, w, h)`；
   `setBackfill(idleMs >= 300)`；按同一 idle 判定 `pipeline->setLodProxy`
   （交互帧 = 配置阈值，静止帧 = 0）；Hi-Z 开启且文件有 tile 表时，轮询
   所有已完成、未消费的 tileVisible mask 并喂给 `setTileOcclusionMask`。
7. `glViewport` + 清颜色/深度（固定深色背景）。
8. `scheduler->update(eye)` 返回完整激活掩码。
9. 记录 `[sched]` 遥测（`--motion-test` 时每 15 帧）。
10. `pipeline->render(...)`：reset → cull → fence → tileVisible 快照 →
    主 MDI → 代理 MDI（可选）。
11. `pipeline->updateHiZ(...)`（Hi-Z 开启时，必须在 swap 前）。
12. 轮询 GPU cull / instance-cull / draw 计时，emit `gpuSample`。
13. ImGui HUD（Statistics + Load model）；`--no-hud` 跳过。
14. `swapBuffers`（`--no-present` 时跳过，仅吞吐测量）。
16. `BudgetController.update(interacting, complete)`；把
    `budgetFor(interacting)` 写回 scheduler，作用于**下一帧**。
17. `profile::endFrame()`；每秒打印 HUD 行；到达 benchmark 时长退出。

### 7.1 8 槽环形缓冲

Cull 输出存在 8 对独立的 `(count, command)` 缓冲中。draw 消费刚写入的
槽；HUD/遥测只读 fence 已 signalling 的槽（最旧优先），因此 CPU 路径
不等待 GPU。每槽 cull 后 `glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE)`。
tileVisible 另有 8 槽 staging 环：`render()` 在 cull fence 后把
`tileVisibleSsbo` 用 `glCopyBufferSubData` 复制到下一槽并挂 fence，
`pollTileVisibleMask()` 只消费已 signalling、未消费的槽。OSG 3.6.5 未
暴露该入口点，经 `wglGetProcAddress` 一次性解析；解析失败仅关闭该
**提示**通道，不影响正确性。

## 8. 剔除与 LOD 绘制

```mermaid
flowchart LR
    act["tile 激活掩码<br/>CPU 上传 SSBO"] --> p1["phase 1 tile 视锥<br/>GPU"]
    act --> hizp["phase 1.5 Hi-Z tile 测试<br/>GPU 可选"]
    p1 --> p2["phase 2 实例遍历<br/>GPU"]
    hizp --> p2
    p2 --> lod{"LOD 命中且本帧交互?"}
    lod -->|"是"| plist["共享代理列表<br/>binding 10"]
    lod -->|"否"| compact["逐几何 compact 列表"]
    plist --> cmdp["代理命令<br/>索引 geometryCount"]
    compact --> cmdm["主命令数组"]
    cmdp --> mdi2["第二条 MDI<br/>立方体 VAO"]
    cmdm --> mdi1["主 MDI<br/>geometryCount 条"]
    mdi1 --> fb["默认帧缓冲"]
    mdi2 --> fb
```

- **Phase 1**：`tile_cull.comp.glsl`，每 tile 线程，p-vertex 测试。若
  `boxInFrustum(场景 AABB)` 为真（或视锥剔除关闭）则整段跳过，
  `uAllVisible=1` 让 phase 2 也不读 tileVisible。
- **Phase 1.5**：Hi-Z 开启、金字塔就绪、文件有 tile 表且相机未动时，
  用 `hiz_test` 取代 phase 1；`uAllVisible` 强制为 0，确保遮挡测试运行。
- **Phase 2**：有 tile 表时按 tile×chunk 派发，每工作组 128 实例；
  `tileVisible[tile]==0`、`tile >= activeTileCount`、
  `tileActivation[tile]==0` 都在触碰实例前退出。legacy 文件逐实例线程，
  门控来自实例自己的 `tileId`。
- **LOD 分流**：`uLodPx` 在分类特性 `--lod-px` 或代理帧阈值
  `--lod-proxy-px`（默认 50.0）时非零；`px = scale * pixelScale / d`，
  `pixelScale = height / (2 tan(fov/2))`，fov=0.9。代理路由只在
  `allowProxy && lodProxyActive()` 时开启；`renderPick` 恒 false。
- **代理几何**：24 顶点单位立方体使用**独立 VAO/VBO/EBO**，属性布局与
  模型 VAO 相同，绝不修改文件背书的 VBO/EBO；角点按模型同编码
  `q = round(n * 16383) - 16384`，对任意几何 AABB 帧解码即包围盒角点，
  一个静态立方体服务所有实例。
- **绘制**：主 MDI drawcount=`geometryCount`；代理帧再以
  `uProxyDraw=0`、立方体 VAO、同一命令缓冲的字节偏移
  `geometryCount * 20` 提交 1 条命令。`drawCalls` 记为 2；
  GL_TIME_ELAPSED 绘制查询覆盖两条 MDI，AIMD 看到真实成本。
- **透明**：仅 `hasColors` 时启用 alpha 混合；两条 MDI 共享同一状态。
- **背面剔除**：viewer 在 header 有 `kFlagWindingUnified`、无
  `kFlagHasMirrored` 且特性开启时启用 `GL_CULL_FACE`（CCW）；镜像实例
  会翻转屏幕绕序，单一 GL 状态无法逐实例表达，故整体豁免。

## 9. 渐进调度（ProgressiveScheduler）

```mermaid
flowchart TD
    start["update 入口"] --> seen["刷新 tile 最近可见时间<br/>priority > 0"]
    seen --> resort{"眼位移超过 5% 对角线<br/>或视图矩阵变化?"}
    resort -->|"是"| prio["重算优先级<br/>投影像素面积<br/>视锥外 = 0"]
    resort -->|"否"| walk
    prio --> sort["按优先级降序排序"]
    sort --> walk["每帧从队首重新遍历"]
    walk --> mask{"有遮挡提示?"}
    mask -->|"是"| pass1["第一趟 mask != 0"]
    pass1 --> pass2["第二趟 mask == 0"]
    mask -->|"否"| single["单趟"]
    pass1 --> idle
    pass2 --> idle
    single --> idle
    idle{"静止 ≥ 300 ms?"} -->|"否"| nav{"导航且 priority = 0?"}
    idle -->|"是"| cap
    nav -->|"是"| stop["停止遍历<br/>离屏不消耗预算"]
    nav -->|"否"| cap{"达预算或工作集上限?"}
    cap -->|"否"| next["激活下一个 tile"]
    next --> walk
    cap -->|"是"| evict{"active 超过 max-active?"}
    stop --> evict
    evict -->|"是"| kill["驱逐离屏且 3 s 未可见 tile<br/>最多 1024/帧"]
    evict -->|"否"| done["返回完整激活掩码"]
    kill --> done
```

- **优先级** = AABB 8 角投影的屏幕包围矩形像素面积；视锥外（p-vertex
  6 平面测试）为 0；相机在 tile 内部（部分角在 w≤0 后方）为 2e9。
  `setViewProjection` 只在矩阵或视口变化时让排序失效；眼位移超过
  场景对角线的 5% 也触发重排。排序键含确定性的 id tie-break。
- **逐帧重走**：不保存激活游标。转向后新视角 tile 会被重排到队首，
  游标会越过它们造成“转到哪里哪里不加载”；每帧 O(T) 遍历对 ~1 万 tile
  可忽略，已激活 tile 只做布尔跳过。
- **导航/回填**：`main` 在 idle < 300 ms 时 `setBackfill(false)`，
  遍历在第一个 priority=0 的 tile 处**停止**；静止 ≥300 ms 后
  `setBackfill(true)`，同一遍历继续回填全模型。激活掩码单调（除驱逐）。
- **遮挡提示（第 26 轮）**：`setTileOcclusionMask` 复制的 mask 只作为
  **排序**输入。有 mask 时分两趟遍历同一优先序：先 mask!=0，再 mask==0；
  两趟都保留导航停走与工作集上限规则，**永不因 mask 跳过 tile**。
  遮挡掩码逐帧突变，硬门控会饿死转向后的新区域（Cesium
  “stop refinement, not cull”；`PARITY_ROADMAP §6`）。掩码来自
  tileVisible 的 8 槽读回：静止期是 Hi-Z 结果，运动期退化为纯视锥
  tile pass 结果；可能过期数帧。allVisible 短路帧读回全零，只让该次
  排序退化为单趟，无害。
- **工作集驱逐（第 21 轮）**：`--max-active` 默认 4,000,000，0 关闭。
  当 active 超过上限且存在视投影时，驱逐“离屏 + 3 s 未可见”的 tile，
  每 update 最多 1024 个；可见 tile 永不驱逐，所以上限是软上限。
  驱逐只回收活跃集/绘制工作集，GL 缓冲仍为全量（out-of-core 属
  `PARITY_ROADMAP §2` P2）。

## 10. 帧预算控制器（BudgetController）

```mermaid
flowchart LR
    sample["GpuSampleEvent<br/>draw + cull ms"] --> med["最近 8 采样中位数<br/>ctrl"]
    jump["cameraJump"] --> burst["burst = 60 帧<br/>32768/帧"]
    fps["--target-fps 默认 60"] --> dead["死区<br/>shrink = 0.78 x 1000/fps<br/>grow = 0.63 x 1000/fps"]
    med --> cmp{"ctrl 与死区"}
    dead --> cmp
    cmp -->|"高于 shrink"| shrink["预算 x0.85<br/>地板 1024<br/>冷却 8 帧"]
    cmp -->|"低于 grow 且冷却结束"| grow["预算 x1.10 + 1<br/>上限 8192"]
    cmp -->|"死区内"| hold["保持"]
    shrink --> clamp
    grow --> clamp
    hold --> clamp
    interact["交互 idle < 300 ms"] --> clamp["交互钳制<br/>1024 - 4096 按 headroom"]
    burst --> eff
    clamp --> eff["budgetFor<br/>本帧实际预算"]
    fixed["--fixed-budget / --budget"] --> eff
```

| 量 | 当前值 / 行为 |
|---|---|
| 输入 | `gpuSample.gpuMs = lastGpuDrawMs + lastGpuCullMs`；`sampleCount` 去重，同一 GL 查询结果不被消费两次。 |
| 中位数 | 最近 8 个有效采样；`totalSamples > 8 && historyCount >= 4` 才调速。 |
| 死区 | target fps 开启：`shrink = 0.78 * 1000/fps`、`grow = 0.63 * 1000/fps`；默认 60 fps 即 13.0 / 10.5 ms。关闭或 fps=0 回退固定 13.0 / 10.5。 |
| 收缩 | `ctrl > shrink` → budget ×0.85，地板 1024，进入 8 帧冷却。 |
| 增长 | `0 < ctrl < grow` 且冷却结束 → budget ×1.10 + 1，上限 8192。 |
| 交互钳制 | `interactiveBudget = 1024 + headroom * (4096-1024)`；`headroom = clamp((12 - ctrl)/(12 - 7), 0, 1)`。交互时 `budgetFor = min(sched, interactive)`。 |
| 瞬移突发 | `cameraJump` 置 60 帧；`burstFrames >= 15` 的帧至少 32768/帧，最后 15 帧线性退坡到 0 额外量。 |
| 固定预算 | `--budget n` 钉死并关闭 AIMD/突发/target-fps；`--fixed-budget` 只把预算钉在 4096 并关闭 AIMD，JumpBurst 仍可抬升实际预算；`--adaptive-budget` 解除钉死。 |
| 暂停 | `scheduler->complete()` 后不再 AIMD 调速。 |
| 完成前 | 控制器只改**流入**预算；已激活几何不消失，预算为 0 也不截断渲染集。 |

`--no-present` 只测 GPU 吞吐，不能用于调度/一致性分析（提交会超过
GPU，active 瞬间到顶）。

## 10.x 后处理与帧预算可见驱逐（2026-12-11/12）

- **TAA**（默认开，`--no-taa` 关）：MRT/offscreen 场景目标 + history
  ping-pong（RGBA16F）+ velocity 重投影 + variance clipping；Halton 抖动仅在
  相机移动时推进，静止画面收敛；调度器使用未抖动的 `schedulerViewProj`，
  TAA 不会令 tile 顺序每帧失效。MSAA 与 TAA 互斥（TAA 优先）。
- **IBL**（默认开，`--no-ibl` 关）：程序化天空投影为三阶 SH，`instance.frag`
  按 N 方向取辐照度（镜面按反射方向 * F0 * 粗糙度衰减）。
- **镜面 AA**：按法线方差过滤 GGX 粗糙度，抑制高光闪烁。
- **帧预算可见驱逐（策略 B，默认开，`--no-cap-evict-visible` 回退）**：
  `BudgetController` 测得的帧时间超过目标时，active-cost cap 可以降到当前
  工作集以下（每帧最多 6%）；`ProgressiveScheduler` 先驱逐离屏低优先级
  tile，仍超预算时按优先级尾部驱逐屏内 tile，并给 30 帧再激活冷却。
  整模全览、无法靠离屏回收满足预算的模型（S1_Combined）由此回到 60fps，
  代价是显示部分构件。

## 11. 特性开关、信号与遥测

### 11.1 开关（`src/viewer/features.h`）

X-macro `FVM_VIEWER_FEATURES` 同时生成 enum、默认值、CLI 元数据与解析器。

| 开关 | 默认 | 参数 | 作用 |
|---|---|---|---|
| FrustumCulling | 开 | `--no-frustum` | 关闭 cull 内视锥测试。 |
| HizOcclusion | 开 | `--no-hiz` | GPU Hi-Z 遮挡；默认路径。 |
| LodClassification | 关 | `--lod-px <f>` | 仅统计低于阈值的实例数，不改绘制。 |
| LodProxyDegrade | 开 | `--no-lod-proxy` / `--lod-proxy-px <f>` | 交互帧代理降载，阈值默认 50.0 px。 |
| WorkingSetEviction | 开 | `--no-eviction` / `--max-active <n>` | 活跃集软上限，默认 4,000,000。 |
| AdaptiveBudget | 开 | `--adaptive-budget` / `--fixed-budget` / `--budget <n>` | 中位数 AIMD。 |
| JumpBurst | 开 | `--no-jump-burst` | 瞬移突发。 |
| TargetFpsBudget | 开 | `--no-target-fps` / `--target-fps <f>` | 用目标 fps 换算 GPU-draw 死区，默认 60。 |
| Telemetry | 关 | `--motion-test` / `--no-telemetry` | `[sched]` 运动日志。 |
| FrameHash | 关 | `--frame-hash` | 基准结束打印深度哈希。 |
| LodProbe | 关 | `--lod-probe` | CPU 抽样屏幕尺寸分布。 |
| Hud | 开 | `--no-hud` | ImGui HUD。 |
| Present | 开 | `--no-present` | 跳过 swap，仅吞吐测量。 |
| BackfaceCulling | 关 | `--backface` | 显式开启背面剔除；默认双面渲染（真实资产含单面片）。 |
| AlphaBlend | 开 | `--alpha-blend` / `--no-alpha-blend` | 两趟透明（几何分类 + 逐实例远到近）；`--no-alpha-blend` 回到旧单趟不透明路径。 |
| Edges | 关 | `--edges` | 特征边叠加（独立 LINES pass，深度写入关闭）。 |
| Msaa | 关 | `--msaa` / `--msaa-samples <n>` | 窗口 MSAA，默认 8x；激活时自动关闭 Hi-Z 与 frame-hash，且与 TAA 互斥（TAA 优先）。 |
| Ssao | 开 | `--ssao` / `--no-ssao` / `--ssao-radius <f>` | 深度-only SSAO，默认半径 0.6 m；MSAA/线框下关闭。 |
| Ibl | 开 | `--ibl` / `--no-ibl` | 三阶 SH 环境光（程序化天空投影），替代固定半球环境光。 |
| CostBudget | 开 | `--cost-budget` / `--no-cost-budget` | tile 成本按三角形数而非实例数计入预算。 |

此外 `CliOptions` 默认 `taaEnabled = true`、`mrtEnabled = true`、
`offscreenTargets = true`（`--no-taa` 同时关闭 MRT/TAA；TAA 开启时 MSAA 被禁用）。
**注意**：表中 Telemetry/FrameHash/LodProbe 默认关（需显式开启），与上表一致。

`--budget n` 会同时关闭 AIMD、JumpBurst、TargetFpsBudget；
`--adaptive-budget` 解除此前的 `--fixed-budget`/`--budget` 钉死。
`--target-fps 0` 回退固定死区，不是关闭 AdaptiveBudget。

### 11.2 信号接线

```mermaid
flowchart LR
    loop["帧循环"] -->|"configChanged"| bus["FeatureBus"]
    poll["GPU 查询轮询"] -->|"gpuSample"| bus
    input["输入 / 相机"] -->|"cameraJump"| bus
    bus --> cfg["configChanged<br/>Pipeline / Scheduler / BudgetController"]
    bus --> budget["gpuSample + cameraJump<br/>BudgetController"]
```

当前实际接线（`main.cpp`）：

- `configChanged` → `applyFeatureConfig`：重新配置 Pipeline 的
  frustum/Hi-Z/LOD 阈值、Scheduler 的 `maxActive`、BudgetController。
- `gpuSample` → `BudgetController::onGpuSample`。
- `cameraJump` → `BudgetController::onCameraJump`。
- `updateHiZ`、telemetry 与 HUD 由帧循环直接调用（曾经 emit 给总线的
  三个无订阅信号已删除）。
- 另有 UI 信号 `modelLoaded` / `conversionFinished` / `instancePicked`
  用于 HUD 加载与属性打印。

### 11.3 遥测

- `[sched]`：`--motion-test` 每 15 帧；字段含
  active/visible/budget/eff/actual/gpu/ctrl/evict/atiles。
- `[hiz]`：`frames used / skipped(camera moved)`。
- `[lod]`：分类候选占比；`[lod-proxy] px / last / max`。
- `[verify] depth-hash=...`：A/B 正确性门禁（见 §14）。
- `[validate]`：cull-outputs / hide-instance 两行结论。

## 12. 拾取、属性、选择与隐藏

- 拾取目标是 **1x1** R32UI + 24 位深度 FBO。`makePickViewProj` 在
  NDC 上斜切投影，使光标像素覆盖整个 1x1 视口；z/w 不变，深度与主
  pass 一致。
- 拾取 pass 使用独立的 count/command 缓冲，且 `allowProxy=false`，
  永不走 LOD 代理；`uHasColorsPick=0`（R32UI 目标不能混合）。
- `pickTarget.read()` 返回 `instanceId + 1`（0=背景）；
  `readDepth()` 用于反投影命中点到世界空间，PUSH 即把 orbit/zoom
  pivot 设到该点。未命中回退 `lastPickPivot`（首次前为模型中心）。
- 属性查询：`PropertyQuery` 按 `propertyId` 直接索引扁平表；
  名称、键、值全是映射文件视图。
- 隐藏/恢复：`Pipeline::setVisible` 只写该实例 48 B 记录的
  `visible` 字段（GPU SSBO，偏移 `instanceId*48 + offsetof(visible)`）。
- 选中/隔离：per-instance uint 掩码 SSBO（binding 11），变化时整块上传；
  fragment 按掩码 tint，cull 在 `uIsolate=1` 时丢弃非选中实例。交互为点击
  替换、Ctrl+点击切换、`I` 隔离、`C` 清空、`H` 隐藏选中（`BENCHMARK §43`）。
  矩形框选与子树选择仍为开放差距。

## 13. 内存预算

以下为 stress_310k 的组成；单位 MB 为 `bytes / 1024²`（与 viewer 打印一致）。

| 项 | 大小 / 公式 |
|---|---|
| Instance SSBO | `N * 48 B` = 14.9 MB |
| Compact 索引 | `N * 4 B` = 1.2 MB |
| ProxyList | `(N + 1) * 4 B` = 1.2 MB |
| Selection | `N * 4 B` = 1.2 MB，per-instance 选中掩码 |
| Colors | 可选；有颜色段时 `N * 4 B` = 1.2 MB，否则 1 条哑元（310k 实测无颜色段） |
| 命令 + counts | 9 对缓冲（8 槽环 + pick）× `(G+1)*20 B` 与 `G*4 B`；G=1 时约 0.4 KB |
| Tile / TileVisible / Activation | `T*(48+4+4) B`，T=303 约 17 KB |
| 遮挡代理 | `T * 8 * 32 B`，T=303 约 78 KB |
| tileVisible staging 环 | `T * 4 B * 8`，T=303 约 10 KB |
| 立方体代理 | 24 顶点 × 8 B + 36 × 4 B = 336 B |
| VBO/EBO | 每唯一几何 `8 B/顶点 + 4 B/索引` |
| **实测 GL 缓冲** | stress_310k **16.6 MB**；stress_10m 534.6 MB；S1_Combined 217.1 MB（`BENCHMARK §21.2`） |
| **实测进程 RSS 峰值** | stress_310k **120.9 MB**（`BENCHMARK §4`） |

属性表位于映射文件内，不重复占 GL 显存；`glBufferBytes` 是 iGPU 上
唯一可靠的精确指标（`gpu_resources` 逐缓冲累加，含 staging 环）。
驱逐只回收活跃集，不释放 GL 缓冲；显存回收属 out-of-core 后续项。

## 14. 正确性门禁与验证

- **`--validate`**（必须配合 `--benchmark <n>`）：
  1. 先把渐进激活排空到 `scheduler->complete()`，再重绘一次，
     避免两次计数之间新激活污染期望值；
  2. `validateVisibleCounts` 回读每几何 counts 与命令，断言
     `counts[g] == commands[g].instanceCount` 且
     `counts[g] <= geometryCapacity[g]`；
  3. 隐藏实例 N/2，再渲染并断言可见数恰好减一，然后恢复。
  标准形式：`fvm_viewer <model>.fvm --validate --benchmark 6 --all-tiles`。
- **`--frame-hash`**：基准结束 `glReadPixels` 读深度缓冲，FNV-1a 64
  位哈希；同相机、同激活集的两配置哈希相同即几何一致。渐进激活的
  哈希不可逐位比较（帧数随负载变化，激活集不同）；确定性 A/B 必须
  加 `--all-tiles`。截图不作为门禁（捕获噪声 0.5%–5%）。
- **`--pick-test --pick-xy x y`**：headless 复用与 GUI 相同的 `pickAt()`。
- **`--motion-test` + `tools/analyze_sched_log.py`**：断言 active 单调
  （除驱逐）、visible ≤ active、运动期 `eff` 符合钳制、静止恢复预算。
- **转换器自检**：属性重排后逐实例校验 `source_mesh`，失败 exit 4。
- 修改 cull/reset/调度路径后必须跑 validate 两场景（stress_310k 与
  occlusion_walls_proxy）并对比 `--frame-hash --all-tiles` 基线。

## 15. 已退役实现（历史注记）

- **CPU 软件遮挡剔除**：第 5 轮落地、第 15 轮停用、第 21 轮连同
  `occlusion.h/.cpp`、CLI/env 与 `setExternalTileMask` 整体删除。
  它曾以近→远提交顺序工作（最远面 zMax 缓冲对顺序敏感；“最大遮挡物
  优先”只适用于最近深度 z-buffer）。停用原因是光栅化过度剔除、深度
  哈希证明会丢几何，与近→远顺序无关。历史细节见
  `BENCHMARK §11/§16/§20/§22/§28`。
- **归一化 Morton-chunk 分桶**：第 7 轮替换为物理 Cell 网格；
  `--legacy-morton` 仅保留 A/B。旧分桶让 tile AABB 沿视线深度交错，
  是 CPU 遮挡零收益的结构性根因（`BENCHMARK §9/§13`）。
- **激活掩码 1024 上限**：第 11 轮修复；此前超过 1024 个 tile 完全
  不受激活门控，大模型“照常全画”（`BENCHMARK §18`）。
- **reset 整段 command 拷贝**：早期只覆盖缓冲 1/5，第 13 个几何起
  instanceCount 过期；现只清 `instanceCount`（`BENCHMARK §6.4`）。
- **tile-size < 128 越界读**：第 10 轮加 chunk 早退；旧数据中
  非 128 倍数 tile 的可见数不可信（`BENCHMARK §17.2`）。
- **帧时 AIMD**：第 25 轮退役，改为 target fps 换算 GPU-draw 死区；
  旧 `minBudget/maxBudget`（256/500k）删除（`BENCHMARK §32`）。
- **交互截断渲染集**（interactiveCap）：第 8 轮回退；交互期永远
  不隐藏已激活几何，只钳制“流入预算”，渲染级降载走 LOD 代理
  （`BENCHMARK §15/§34`，`PARITY_ROADMAP §3`）。

## 16. 参考

- 差距与优先级：`PARITY_ROADMAP.md`。
- 每轮测量：`BENCHMARK.md`。
- 外部资料：`NAVISWORKS_PIPELINE.md`、`NAVISWORKS_RESEARCH.md`。
- 代理操作约定：`../AGENTS.md`。
