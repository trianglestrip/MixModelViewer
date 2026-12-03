# 转换器与渲染器对齐路线图（对比 Navisworks）

日期：2026-12-03。范围：`fbx2fvm`（转换）与 `fvm_viewer`
（GPU 驱动渲染）应如何在目标工作负载下对齐 Navisworks 的能力——
约 310k 个 FBX 实例、以静态场景为主、逐实例的选择/隐藏/属性查询、
低内存、流畅的大场景显示。

输入参考：`NAVISWORKS_RESEARCH.md`（格式 + 数据模型）、
`NAVISWORKS_PIPELINE.md`（渲染管线）。实测结果记录在
`BENCHMARK.md`。

## 1. 管线阶段对照

| Navisworks 阶段 | 我们的对应实现 | 状态 |
|---|---|---|
| 准备（细分、清理、拆分） | `fbx2fvm` 提取 + 量化（ufbx） | 部分——缺少网格整形（mesh conditioning） |
| 加载（流式、异步 IO） | mmap 零拷贝整文件 | 不同路线——见 4.5 |
| 扁平化（实例列表、BVH） | 扁平实例表 + tile 表 | tile 表目前为索引顺序 |
| 剔除——视锥 | GPU compute 逐实例平面测试 | 可用，尚无层级 |
| 剔除——优先级/预算 | 逐帧 tile 预算，与视点无关的顺序 | 顺序不随视点变化 |
| 剔除——遮挡 | 无 | 缺口 |
| 简化（VBO 池） | `glMultiDrawElementsIndirect`，1 次 draw call | 已超越 Navisworks |
| 顶点（烘焙变换） | `gl_BaseInstance` + 顶点着色器反量化 | 已超越 Navisworks |
| 交互（选择/隐藏/属性） | 1x1 pick FBO、隐藏/恢复、扁平属性查询 | 基本达到对齐 |

## 2. 能力对齐矩阵

| 能力 | Navisworks | fbxViewer 现状 | 差距 / 行动 |
|---|---|---|---|
| 场景扁平化 | 语义树 -> 扁平实例列表，二者分离保存 | 由 FBX 节点生成的扁平实例表 | 已对齐；属性树保留在 CPU 侧 |
| 实例化 | 转换/追加/加载/保存时"合并重复项" | 仅通过 FBX 节点->网格映射共享几何体 | 相同网格无哈希去重——转换器工作 |
| 逐实例空间数据 | 每个实例带 bbox，其上建 R-tree | `tileId = i/4096` 索引桶，非空间 | **Morton 排序的空间 tile + 每 tile AABB** |
| 视锥剔除 | CPU BVH 遍历 | GPU 逐实例平面测试 | 增加 tile 级预 pass（两阶段剔除） |
| 帧预算 | 期望 fps 的优先级遍历，超出预算即停 | 固定 tile 激活顺序 | 随视点的 tile 优先级 + 实测时间预算 |
| 遮挡剔除 | CPU 软件光栅化器，最高 3x | 无 | compute pass 中的 GPU Hi-Z 深度金字塔 |
| draw 合批 | CPU VBO 合并并烘焙顶点 | 1 次 MDI 调用，无顶点拷贝 | 已完成——不照搬其方法 |
| 渐进式显示 | 导航时预算降低细节 | 固定顺序 tile 预算 | 同样的预算，优先级 = 相机距离/尺寸 |
| 加载 | 懒加载块、预测性 IO、常驻 stub | 整文件 mmap，0.3 ms | mmap 是本地快速路径；out-of-core 稍后（4.5） |
| 属性 | 按遍历顺序的 64KB 块 | 按实例顺序的扁平 blob | tile 落地后按 tile 顺序分组 blob |
| 选择/隐藏/隔离 | 树语义、隔离集 | 单实例拾取 + 隐藏/恢复 | 后续做选择集 / 子树隐藏 |
| 剖切 / 测量 / 碰撞 | 产品功能 | 无 | 超出渲染器基准测试范围 |

## 3. 转换器路线图（fbx2fvm）

### 3.1 空间 Morton tile + tile AABB 表（P0——已于 2026-12-03 落地）

- 按实例归一化世界坐标的 Morton 码排序实例；将排序结果切分为固定
  大小的 tile（1024 实例/tile，`--tile-size`）；每个 tile 得到一个
  AABB（按每个成员的世界半对角线扩展）和一段连续的实例区间；
  tile 内部实例按 `geometryId` 排序。
- 新增 FVM section `kSectionTileTable`（kind 10）：每 tile 48 B——
  `vec4 minAabb, vec4 maxAabb, u32 instanceOffset, u32 instanceCount, 2 x pad`
  ——因此 tile 表可作为单个 SSBO 直接上传，无需转换。
- `tileId` 变为 tile 索引；`tile` 属性值随之更新。
- `--tile-size 0` 写入旧式索引桶文件，使两种剔除策略可从同一
  二进制做 A/B 对比。
- 结果：正确性门禁（validate + pick + hide 回归）在两种文件变体上
  均通过；Iris Xe 上的性能结论好坏参半——见 `BENCHMARK.md` 第 9.6 节
  （Intel 驱动上每 group 的开销淹没了 compute 收益；RTX 复测待做）。
  该结构是 4.4（遮挡）与 4.5（流式）的前提。

### 3.2 网格整形（P1）

- 去除重复与退化三角形、统一绕序、生成法线（ufbx 已生成法线；
  补齐其余）。
- 超过数千三角形的网格进行拆分——先流形拆分，再空间拆分——使
  真实 CAD 资产上的 tile 保持细粒度。

### 3.3 几何去重（P1）

- 对每个网格哈希（量化后顶点 + 索引）；把重复项合并为一个几何体
  供实例共享。这正是 Navisworks 的"合并重复项"，它能成倍放大
  MDI 效率：更少几何体 -> 更少命令 -> 更少浪费的 indirect 槽位。
- 在带有逐节点重复网格的真实 FBX 上测量（合成场景已共享几何体，
  因此收益只在真实资产上体现）。

### 3.4 属性 blob 分组（P2）

- 将属性记录重排为 tile 顺序，使未来的 out-of-core 构建能把属性
  与其所属 tile 一起换页。

## 4. 渲染器路线图（fvm_viewer）

### 4.1 两阶段 GPU 剔除（P0——已于 2026-12-03 落地）

- Phase 1：每 tile 一个线程，平面-vs-AABB 测试（p-vertex），写入
  `tileVisible[t]`；当 CPU 证明场景包围盒整体在视锥内时完全跳过
  （`uAllVisible`）。
- Phase 2：tileCount x groupsPerTile 个 workgroup，每个 128 实例，
  算术寻址（不加载 tile 记录）；不可见 tile 的 workgroup 在触及
  实例前退出；旧式文件通过 `uHasTiles` 在同一着色器中保留
  逐实例线程路径。
- reset 着色器在命令流内部将 `tileVisible` 清零（不经 CPU
  `glBufferSubData`）。
- 顺带修复：未绑定 SSBO 的未定义行为（在 uniform 上分支，绝不在
  `tiles.length()` 上分支）——此前无 tile 文件什么都画不出来。
- 结果与 Iris Xe 性能结论：`BENCHMARK.md` 第 9 节。

### 4.2 随视点的渐进式调度（P1）

- 按相机距离/投影尺寸对 tile 排序；仍按预算激活，但按视点顺序；
  以**实测**帧时间限制每帧提交的实例（或命令）数上限，并提供
  目标 fps 旋钮（`--target-fps`）。
- 这是 "Guarantee Frame Rate" 的直接对应实现。

### 4.3 CPU 软件遮挡剔除（Navisworks 式对照实现）——已落地（第 5 轮，2026-12-04）

- 状态：**已实现并验证机制，但在当前资产上遮挡增益为 0**（结构性限制，
  见「结论」）。基础设施保留常驻，等待 tile 分桶改进后即可生效。
- 实现（与原计划的差异按实际落地记录）：
  1. `src/gpu/occlusion.h/.cpp`：`OcclusionCuller`，低分辨率远深度缓冲
     默认 **160x90**（float32，约 57 KB；可用 `--occlusion-res WxH` 调整，
     实测 256x144 与 160x90 剔除数完全一致而成本差 2 倍）。
  2. 近到远排序（tile 中心到相机距离升序）+ p-vertex 视锥测试（与
     GPU tile pass 同语义）+ 保守光栅化（每 tile AABB 12 个三角形，
     边函数膨胀半个像素，保守方向恒偏可见）。
  3. 单趟「判定即写入」：像素级深度测试与远深度写入合并为一趟，
     仅在该像素处 tile 盒确实位于最前时写入 zMax（全遮挡 tile 零
     写入，不污染遮挡数据）；探针模式找到首个未遮挡像素即提前返回。
  4. 与 GPU 管线的整合走 `Pipeline::setExternalTileMask` → cull() 内
     `glBufferSubData` 直接覆盖 `tileVisibleSsbo` 并跳过 GPU phase 1
     （phase 2 照常读掩码），**未改任何 shader**。原计划写的
     uTileActivation 路线被放弃——掩码语义与 tile 可见性天然对齐，
     且不占 1024 项 uniform 预算。
  5. 验证期间发现并修复两个光栅化 bug（单元复现于
     `tools/occlusion_unit_test.py`，双盒场景后盒被正确剔除）：
     - **空白像素写入门失效**：`zMax > depth` 在 depth=INF 时恒假，
       深度缓冲永远为空，遮挡永不触发；修复为
       `depth==INF || zMax > depth` 时写入。
     - **四边形条带式拆分漏盖楔形区**：`(f0,f1,f2)+(f1,f2,f3)` 在
       两对角线间留下未覆盖三角，深度覆盖呈"瑞士奶酪"；修复为
       扇形拆分 `(f0,f1,f2)+(f0,f2,f3)`。
  6. 期间还修复了历史遗留的**边函数系数符号反转**（原实现算出的是
     `-cross(b-a, p-a)`，接受半平面取反，实际光栅化的是三角形外部
     条带而非内部）。
- 结论（第 5 轮实测）：机制正确但**当前资产上遮挡增益为 0**——
  stress_310k（303 tile）与专门构造的分层墙体场景均无 frustum 之外的
  额外剔除。根因是**转换器的 Morton-chunk tile 分桶**：三轴归一化到
  21 bit 后 Z-order 对场景长宽比不可见，chunk 边界随机跨越深度层，
  导致 tile AABB 沿视线深度交错（密集体素场景，盒深 51 > 间距 30）
  或跨墙（分层场景）。远深度判据要求「后置 tile 的 zMin ≥ 前置盒的
  zMax」，深度交错的盒在数学上永远无法满足。
- 后续（P2 前置）：把 tile 分桶从 Morton-chunk 改为**空间网格分桶**
  （按物理尺寸划分而非归一化 Z-order 分块），使 tile AABB 尊重场景
  的深度分层——这是遮挡剔除（CPU 或 GPU Hi-Z）产生实际收益的前提。
  CPU 遮挡器本身无需再改动。
- CPU 成本实测（160x90）：0.04 ms/帧（6 tile）～ 7 ms/帧（303 tile
  近景相机，tile 投影大时探针/写入面积增大）；全景远景约 1.2-2.8 ms。
  优化空间：探针增量边函数已落地（乘法全消），进一步需 Hi-Z 分级。

### 4.4 遮挡剔除（P2）

- GPU Hi-Z：用上一帧构建深度金字塔，在 phase 1.5 中用它测试
  tile AABB；保留 Navisworks 的逃生通道：若剔除器成为瓶颈
  （或命中率崩塌），直接绕过进入绘制。

### 4.5 out-of-core tile 流式加载（P2）

- FVM section 目录 + tile 表已能定位每 tile 的数据范围。流式构建
  对文件做 mmap（或压缩的 64KB 分段变体，见
  `NAVISWORKS_RESEARCH.md` 第 7.6 节），只上传相机附近的 tile，
  其余位置保留常驻 stub。本地 mmap 路径仍是能装进内存文件的
  快速路径。

## 5. 非目标（明确不采纳）

| Navisworks 机制 | 不采纳原因 |
|---|---|
| 动态 VBO 合并 | 顶点重复 + 逐实例可编辑性差；MDI + instancing 达到相同的 draw call 数 |
| 三角形条带 / 调色板 / TOKENS 编码 | GL 1.x 时代的体积技巧；量化 + 原生 mmap 在加载时间上更优 |
| CPU 侧 BVH 剔除 | compute 路径扩展性更好；CPU 核心留给流式/解码 |

## 6. 测量协议

上述每个路线图条目落地时都在 `BENCHMARK.md` 附带前后对比表：

- 全场景视图（所有 tile 可见）——防止回归。
- 近距视角（`--orbit-distance-scale`）——展示渐近收益。
- 两个合成场景上跑 `--validate` + pick 回归。
- 由外部采样器给出 RSS 峰值 / 均值。
