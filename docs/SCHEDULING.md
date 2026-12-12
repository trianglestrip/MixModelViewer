# 调度（Scheduling）现状、对照与路线

最后更新：2026-12-08。本文是调度相关的**单一整理入口**：描述当前实现（以 `src/` 为准）、对照 Navisworks 管线思路、列出风险与待办。历史逐轮测量细节见 `docs/BENCHMARK.md`，架构总览见 `docs/ARCHITECTURE.md`。

---

## 1. 目标与约束（与仓库一致）

- 目标场景：**静态为主**、大量实例（如 31 万级）下的逐实例可见性/拾取/属性、渐进流式显示、低 RAM/VRAM，并保持流畅交互体验。
- 硬约束：**60 fps 稳定为前提**；任何改动不得回归 60fps 稳定性（见 `AGENTS.md` / `ARCHITECTURE.md`）。
- 本文只写“当前代码如何工作”；若与代码冲突，以 `src/` 与 `shaders/` 为准。

---

## 2. 当前实现（代码级摘要）

### 2.1 角色划分

| 组件 | 位置 | 职责（调度相关） |
|---|---|---|
| `gpu::ProgressiveScheduler` | 声明 `src/gpu/pipeline.h`（类约 753–895 行）；实现核心在 `src/gpu/pipeline.cpp`（构造/视图/遮挡提示/`update` 等，约 2851–3399 行） | **tile 级单调激活集**：优先级排序、帧预算消耗、两遍遮挡提示重排、工作集驱逐、成本加权与**活跃集成本上限** `activeCostCap`、tile residency 状态与 Win32 预取（尽力） |
| `viewer::BudgetController` | `src/viewer/budget_controller.{h,cpp}` | **每帧流式预算 `schedBudget`**：基于 GPU draw+cull 中位数的 AIMD、目标 FPS 死区缩放、交互夹紧、跳变突发、固定预算模式 |
| `fvm_viewer` 主循环 | `src/viewer/main.cpp` | 持有 Scheduler/Controller；每帧写入 `setViewProjection`、`setBackfill`、`setTileOcclusionMask`、`setLodProxy`，驱动 `update()` 得到 `activation` 传给 `Pipeline`；应用 `setBudget` 与 viewer 侧的 `activeCostCap` 控制 |

说明：**“选哪些 tile 激活”**在 `ProgressiveScheduler` + viewer 的预算策略中完成；`Pipeline` 消费 `tileActivation` 做剔除/绘制与 Hi-Z 相关读回。

### 2.2 ProgressiveScheduler：数据与生命周期（要点）

- 按 `tileId` 建桶：`bucketCount = maxTileId+1`（无实例则为空）。`_tileActivation` 单调置位（已激活不回撤，除非驱逐逻辑将其置 0）。
- **空间/优先级输入**：优先使用文件中的 tile AABB（`model.tileData()`）；legacy 按实例质心近似（半长为 0）。预计算 `_tileHalfDiag`、`_tilePriority`、`_tileCost`、`_totalCost` 等。
- **成本（cost-weighted）**：`_tileCost[t]` 静态部分为该 tile 涉及实例引用几何的三角形数之和，归一化为“实例等效”单位：`triEquiv = max(1, round(sumTris/avgTris))`，`tileCost = max(instanceCount, triEquiv)`（存为 `_tileBaseCost`）。`costWeightedBudget` 打开时，每次重排还会加上屏幕覆盖项：`cost = base + alpha * projectedArea`，`alpha = sum(base)/sum(area)`（两项聚合相等，自校准，无魔数）。激活时记录 `_tileActivatedCost`，驱逐按记录值扣减，因此重排改变成本也不会破坏 `_activeCost`。`costWeightedBudget` 关闭时预算仍按实例数计。`setActiveCostCap(cap==0)` 表示不限制（见 `pipeline.h` 注释）。
- **重排触发**：视点移动超过 `0.05 × 场景对角线` 的平方阈值（`_resortRadiusSq`）时重排，否则复用 `_tileOrder`。

### 2.3 优先级 `P = f(D,A,V)` 与遍历规则（与代码一致）

在 `update(eye)` 内（伪结构描述）：

1. **视图/视锥**：`setViewProjection` 由列主矩阵行向量构建 6 平面（Gribb-Hartmann，归一化），与 GPU tile cull 的约定一致；矩阵/视口变化会使排序失效并重建。
2. **重排时的 V/A 计算**（对每个 tile）：
   - **V（视锥）**：AABB 对 6 平面做 p-vertex 测试；任一平面外则 `tilePriority = 0`（视为不可见于当前视锥，不参与“在屏优先”语义）。
   - **A（屏幕像素面积）**：对 8 角投影，统计 `cw <= 1e-5` 的 `behind` 数：`behind == 8` → `0`；`behind > 0` → `2.0e9`（相机穿越/跨越该盒的保守大值）；否则 `priority = max((maxX-minX)*(maxY-minY), 1e-3)`。
   - 排序：若有有效投影，主键为 `tilePriority` 降序；并列/无投影回退时用角尺寸近似（`halfDiag` 与眼距相关的比较，见 `pipeline.cpp` 中实现）作 tie-break。
3. **激活遍历**：
   - 每帧从 `_tileOrder` 头部开始**重新扫描**（不保留游标），避免重排后饿死新出现的高优先级区域。
   - **导航 vs 回填**：`setBackfill(false)` 时（交互中，`main.cpp` 用 `idleMs < kInteractiveMs`，默认 300ms），遇到 `hasViewProj` 且 `tilePriority <= 0` 的 tile 会 **break**（不再继续向后扫视锥外，减少无效预算消耗）；`backfill==true`（空闲）允许继续扫过视锥外 tile 以补全模型（单调激活不撤销）。
   - **遮挡提示（reorder，不 drop）**：若设置了 `tileOcclusionMask`（长度对齐到桶数，缺失视为可见），则分两遍：**pass0 先处理 mask 非 0（优先）**，**pass1 再处理 mask==0**。两遍都会尝试激活（受预算/上限/导航规则约束），因此**不会因历史 mask 把 tile 永久排除**；mask 仅改变“先激活谁”。这与“硬剔除会导致翻转/饿死”的取舍一致（见 §3 对照）。
   - **工作集上限与屏外**：若 `_maxActive > 0` 且 `_activeInstances >= _maxActive`，且当前 tile 被视为屏外（`tilePriority <= 0`）则 **continue**（不为屏外再花预算加载，减轻抖动/无效工作）；屏内仍受预算与成本上限约束。
   - **每帧预算**：按 `costWeightedBudget` 选择单位消耗 `cost`（tileCost 或实例数）；累加到 `_activeCost`/计数，直到达到 `BudgetController` 给出的 `setBudget(...)`（`activatedCost >= _budget` 路径上会 break）。
   - **活跃集成本上限**：若 `_activeCostCap > 0 && _activeCost + cost > _activeCostCap` 则标记达到上限并 **break**（停止本轮更多激活），使超预算场景保持渐进而非一次性压垮帧率。
4. **预测性 IO（Win32）**：激活遍历后，尝试对接下来最多 8 个仍未激活且符合回填/导航规则的 tile 预取其实例 mmap 范围（`PrefetchVirtualMemory`），并把对应 residency 标为 `Prefetched`（尽力，不保证）。
5. **遮挡遥测**：`_occludedDeferred` / `_occlusionCandidates` 为“当前未激活且 mask==0”的 tile 数（用于 HUD/日志）。
6. **驱逐（工作集回收）**：  
   - `overCap = (_maxActive>0 && _activeInstances>_maxActive) || (_activeCostCap>0 && _activeCost>_activeCostCap)`。  
   - 若 `hardMaxActive || overCap` 则 `graceSeconds = 0`，否则 `graceSeconds = 3.0`；单次更新最多驱逐 `hardMaxActive||overCap ? 8192 : 1024` 个 tile。  
   - 仅当存在有效投影且 `overCap` 时扫描：已激活、**屏外**（`priority <= 0`）、且超过宽限才驱逐；驱逐将 `_tileActivation` 置 0，扣减计数与 `_activeCost`，标记 residency 为 `Evictable(3)`（并维护统计）。  
   - **硬上限模式**（`--hard-max-active`）：屏外驱逐仍不够时，按优先级序**从尾部（最低优先级）驱逐屏内 tile**（受控弹出），并给被驱逐 tile 设再激活冷却（`setEvictCooldownFrames`，CLI `--evict-cooldown`，默认 30 次 update），避免逐帧 evict/activate 抖动。  
   - **默认语义**（不开 hard）：**不会驱逐屏内 tile**（避免弹出），因此持续注视大范围场景时 `maxActive` 是“软约束/防失控上限”；硬模式才是严格上限（与 §4 风险一致）。
7. `update` 返回当前 `_tileActivation` 引用。

### 2.4 viewer 侧：BudgetController 与 cost cap

- **每帧流式预算**（`BudgetController::update` + `budgetFor`）：对 GPU draw+cull 中位数（窗口 8）做 AIMD；目标 FPS 开启时用 `shrinkAboveMs = 0.78*(1000/fps)`, `growBelowMs = 0.63*(1000/fps)`（60fps → 13.0/10.5）。交互时用 `controllerMs` 在 fast/slow 区间线性映射到交互预算区间并取 `min(当前schedBudget, 交互预算)`；相机跳变可触发突发预算 ramp。  
- **viewer 额外的活跃集成本上限**（`main.cpp`）：当启用成本 cap 且非 `--all-tiles` 时，根据 `controllerMs` 与目标帧时间（约 `targetMs*0.98` 收缩/冻结策略、`targetMs*0.90` 增长 3%）调整 `activeCostCap`，写入 `scheduler->setActiveCostCap(...)`；达到上限后由 Scheduler 在激活遍历中停止扩张。

### 2.5 与 GPU 侧的衔接（调度结果如何生效）

- `tileActivation` 传入 `Pipeline::render/renderPick` 等路径，控制 tile/实例的可见性激活掩码逻辑（具体由 `Pipeline`/shaders 实现）。
- Hi-Z：`Pipeline` 产生 tile 可见性相关读回（fence 门控），viewer 轮询后喂给 `Scheduler::setTileOcclusionMask` 作为**排序提示**（不是硬剔除激活）。
- LOD 代理：交互期由 viewer 设置 `Pipeline::setLodProxy(...)`（阈值来自 `features.lodProxyPx` 等），与“预算/激活”是正交优化（减少交互时绘制成本）。

---

## 3. 对照 Navisworks（本仓库语境下的映射）

以下对照基于 `docs/NAVISWORKS_PIPELINE.md`（及 `NAVISWORKS_RESEARCH.md` 摘要）中的公开描述，与本仓库**术语/粒度并非一一对应**（Navisworks 为产品级管线；本项目为 FVM+GPU 驱动的研究/工程实现）。目标是：**借鉴其“优先级流式 + 帧率预算 + 遮挡/细节策略”的思想**，明确当前差距。

### 3.1 高层管线理念（对应关系）

| Navisworks（概念） | 本项目对应 | 备注 |
|---|---|---|
| Prepare / Flatten：层级整理为渲染友好结构（实例 + 变换 + 属性等） | FVM 导出/加载：`Geometry` 共享 + `Instance`（变换/颜色/可见性/属性/tile 等），mmap 零拷贝（见 `ARCHITECTURE.md`） | 粒度不同；我们以实例/tile 为调度单元 |
| 空间索引 / BVH、分层裁剪 | tile 表 + per-tile AABB；两阶段/相关 GPU 剔除路径（见 `ARCHITECTURE.md`、`BENCHMARK.md`） | 不是显式 BVH 遍历 API 暴露在调度器里，而是 tile + 优先级排序 |
| 帧率保证 / 每帧预算按优先级喂满再停 | `BudgetController`（`schedBudget`）+ `Scheduler` 按优先序消耗预算；成本上限 `activeCostCap` 限制活跃工作集 | 概念相近：**预算驱动的渐进激活** |
| 预取 / 异步 IO 减少卡顿 | Win32 `PrefetchVirtualMemory` 预取未来若干 tile 的实例范围（尽力） | 较轻量；无完整“按优先级队列的异步加载器+回退”描述 |

### 3.2 优先级公式 `P = f(D, A, V)`（§4.1 思路）

- **Navisworks 公开描述（要点）**：用距离 `D`、屏幕投影面积/相关量 `A`、可见性 `V` 等构成优先级；先裁掉完全在视锥外的，再按优先级沿 BVH/结构推进，**在帧预算耗尽处停止**，未加载细节可在后续帧补上（思想性描述，公式细节未完全公开）。
- **本项目**：
  - `V`：tile AABB 的 6 平面 p-vertex 测试；视锥外 → `priority 0`（且在导航回填策略中影响是否 break）。  
  - `A`：重排时用**投影后 AABB 像素面积**（`max((maxX-minX)*(maxY-minY),1e-3)`），并对 `behind>0` 设极大值；这与“按屏幕占用/用户可见面积优先”更接近**面积主导**的直觉，比单纯几何距离更贴近“先把占屏大的补上”。  
  - `D`：无独立的“距离主排序”，而是作为角尺寸 tie-break（`halfDiag` 与到眼距离相关的比较）。  
  - 遍历：**每帧从头按当前排序扫描**（非保存 BVH 游标+跨帧复用同一游标的叙述），这是实现取舍（简单、便于重排响应），但可能带来 CPU 开销与“已扫过但仍未激活”的重复工作（见 §4）。
- **差异小结**：我们实现了 **V + 面积主导的 A + 角尺寸 tie-break 的 D 类项**，且与视锥一致性明确；与 Navisworks 的“确切产品公式/与 BVH 节点推进细节”**不能画等号**，属于工程化映射。

### 3.3 遮挡 / 节点剔除（§4.2 思路）

- **Navisworks 公开描述（要点）**：有 CPU/SSE 辅助的节点遮挡类处理、以及“节点结果尚未回来时宁可先提交避免 GPU 等 CPU”等取舍（叙述偏定性）。
- **本项目**：
  - GPU Hi-Z 产生 tile 级可见性读回，**仅用于 Scheduler 的 `setTileOcclusionMask` 重排**（两遍：可见优先、遮挡标记延后），**不做硬剔除激活**。  
  - 设计意图：避免遮挡掩码逐帧抖动导致的**饿死/闪烁/转向后大片空白**（与 Cesium 类“停止细化而非硬剔除”的思路相近，见 `SCHEDULING_REVIEW.md` 中引用）。
- **差异/未覆盖**：缺少 Navisworks 式“确定性节点遮挡查询 + 结果就绪前的保守策略”的完整链路；也没有实现“被遮挡候选的两阶段 GPU 救援重绘”的完整版本（见 `TODO_REMAINING.md` 中 Sched-3 的部分描述）。

### 3.4 帧率保证与渐进细节（§3 思路）

- **Navisworks 公开描述（要点）**：设置目标帧率时，用预算约束每帧渲染/加载工作，优先高优先级，时间不足则延后低优先级细节，待相机静止再补全。
- **本项目**：
  - `BudgetController` 以 **GPU draw+cull 中位数**驱动 AIMD 调整 `schedBudget`（并受目标 FPS 死区影响）；交互时夹紧。  
  - `activeCostCap`（viewer 侧根据帧时间动态调整）限制活跃集总成本，避免“全激活导致帧率崩坏”。  
  - “相机静止再补全”：由 `setBackfill(idleMs >= 300ms)` 打开回填遍历（仍在预算/cap 内渐进完成）。
- **差异**：我们没有公开文档那种“显式每帧时间预算切片到加载/合并等子系统”的统一调度器叙述；更偏 **实例/tile 激活预算 + GPU 成本反馈** 的组合。缺少对“纹理/几何 chunk 驻留与回收”的与 Navisworks 同等强度的叙述闭环（见 `TODO_REMAINING.md` 中 residency/VRAM 条目）。

### 3.5 参考文档索引（仓库内）

- `docs/NAVISWORKS_PIPELINE.md`：管线与算法要点（含 P=f(D,A,V)、节点遮挡、Simplify 等叙述）。
- `docs/NAVISWORKS_RESEARCH.md`、`docs/NAVISWORKS_REFERENCES.md`、`docs/NAVISWORKS_SOURCE_SUMMARY.md`：补充研究与引用。
- 本文 §2 为当前代码事实；实现细节以源码为准。

---

## 4. 风险与已知限制（代码级）

1. **`maxActive` 默认偏软，硬模式有受控弹出**：默认驱逐只针对屏外且过宽限的 tile，全屏漫游时活跃数可能远超期望。`--hard-max-active` 会驱逐最低优先级的屏内 tile 以严格守住上限（实测 stress_310k、cap=100k：软模式 active=310k，硬模式 active=99,056），代价是被驱逐区域可能可见地“弹出”；再激活冷却降低抖动但不能消除弹出（见 `pipeline.cpp` 驱逐逻辑与注释）。
2. **遮挡提示为 reorder 非硬 cull**：可减少“先喂到被挡住区域”的概率，但不能保证不激活被长时间遮挡区域的 tile（由预算/cap/backfill 决定）。
3. **成本模型粗粒度**：基于三角形计数归一化的启发式，未建模材质/纹理/像素开销/真实 draw 成本曲线；`activeCostCap` 的自适应依赖 GPU 计时反馈。
4. **重排频率固定阈值**（场景对角线 5%）：极端尺度或特定相机运动模式下可能不理想。
5. **每帧从头扫描 tileOrder**：实现简单但在大 tile 数时有 CPU 成本；遮挡两遍 + 多种分支增加复杂度。
6. **预测预取仅 Windows 且窗口小**；无与调度优先级深度耦合的通用异步加载/驻留队列描述在本层完成。
7. **文档与代码曾存在路径表述偏差**：已在本文纠正为“声明在 header，核心实现在 `pipeline.cpp`”。

---

## 5. 已落地要点（调度，摘要）

> 权威的完成/部分完成与里程碑条目见 `docs/TODO_REMAINING.md`（“Done (verified slices)”等）。此处仅列关键点便于速览：
- 成本上限 `activeCostCap`（Scheduler + viewer 动态调整）、成本加权预算（tile 三角形等效，最小实现）、maxActive/驱逐与 `hardMaxActive`、遮挡 mask 为重排提示（非硬剔除）、Scheduler 内 residency/prefetch/evictable 标记与 Win32 预取等（细节以代码为准）。

## 6. 待办与路线（单点维护）

**调度相关待办的唯一权威列表**：`docs/TODO_REMAINING.md` 中的 **“Scheduling gaps vs Navisworks (analysis)”**（以及其中引用的 Sched-1..4、(0)/(3)/(4) 等条目）。

本文不再重复维护待办清单；若要排期/勾选，请在 `docs/TODO_REMAINING.md` 与 `task.md`（第 7 节）中操作，并保持两者与该小节同步。

## 7. 测试与验证（摘录）

- 门禁与哈希基线：`python tools/run_gates.py`、`docs/BENCHMARK.md`、`task.md`。
- 调度手动验证示例（按仓库实际 CLI）：`--motion-test`，以及 `--max-active`、`--cost-cap`/`--no-cost-cap`、Hi-Z 开关组合等；具体命令与数据以 `docs/BENCHMARK.md` 为准。

## 8. 上层能力 ↔ 调度收益跟踪

> 状态来源：`docs/PARITY_ROADMAP.md` 与 `docs/TODO_REMAINING.md`（那里是权威状态）。本表只记录“上层能力完成后，调度能多得到什么 / 现在缺什么”。

| 上层能力 | 现状（来源） | 对调度的影响 | 下一步 |
|---|---|---|---|
| 纹理 / 材质管线 | 已落地：UV/材质/纹理 section、RGBA8/zlib/BC1/BC7、mipmap、双池、逐层 LRU、VRAM 预算、UV slab 驻留；`tileCost` 已带材质权重（TODO (1)、PARITY §2 P1） | 成本模型已有材质/纹理权重；纹理驻留参与 VRAM 预算 | 仅剩转换器从 FBX 提取内嵌纹理（阻塞：无资产/解码器） |
| 排序透明 | 已落地：两趟 + 逐实例 GPU 排序（第 65 轮，512 条/几何）；>512 退化 compact 顺序（BENCHMARK §78） | 透明趟跟随激活集；排序在 gather 缓冲上完成，不增加 draw call | 保持；大透明集如需全排序再做分级/分块 |
| 大网格拆分 | 已落地：`--manifold-split` 连通分量 + `--split-tris` 空间拆分；实测 S1 无收益、GNI 城市 drawn −5.6%（BENCHMARK §77） | 分量共用实例变换，tile AABB 并集不变；仅逐实例视锥剔除受益 | 若需 tile AABB 紧致，把分量质心烘焙进实例平移（未来项） |
| VRAM cap 验证 | 已完成：实例池自动 sizing + 几何 slab；1M 与 S1_Combined（315 MB）/GNI_Model6（221 MB）的 512MB/1GB/2GB 全部 PASS；预算不足时 auto-slab 计入 UV 槽位，并在会 thrash 时跳过（保留全量几何，避免黑屏）（TODO (3)） | cap 触发时会关闭 Hi-Z/SSAO 并下压 `maxActive`，直接改变遮挡提示与激活上限；跳过 slab 时不再整块驱逐几何 | 维持；需要强制上限时用 `--geom-slab-slots` |
| 帧预算可见驱逐（策略 B） | 已落地（2026-12-12，BENCHMARK §96）：cap 可低于 activeCost（≤6%/帧），按优先级尾部驱逐屏内 tile + 30 帧冷却；`--no-cap-evict-visible` 回退旧 freeze | 整模全览模型（S1_Combined）由 56.4 → **60.4 fps**（窗口），显示约 90–97k/140k 实例；stress/1M 无回归 | 保持；如需完全无 pop 用回退开关 |
| LOD | 不采用（用户决策，见 AGENTS §4/§6） | 超预算场景靠 `activeCostCap` + 渐进激活，无低模替代；交互期仍用 AABB 代理盒降载 | 维持现状，定期复核预算策略 |
| TAA / MRT | 已默认开启（BENCHMARK §90/§93）；TAA 用 variance clipping，静止时 Halton 抖动不再推进（§79） | 调度改用**未抖动**的 `schedulerViewProj`（§93），TAA 不再令 tile 顺序失效；77.5k tiles 下 sched 0.041 ms、35 帧中仅 2 帧重排 | 保持；MSAA 与 TAA 互斥（TAA 优先） |
| 深度预通道 | 已做，可选（TODO Arch-2） | 减少过绘，draw 成本下降，cost cap 可放宽 | 与 cost cap 联动评估 |
| 选择 / 隔离 | 已做（TODO (4)）：多选、隔离、隐藏、**精确像素框选**（全窗口 id buffer + 子区读回，>512² 回退中心近似）、子树 S/H/Iso | isolate 时激活集合由选择掩码决定，调度预算仍适用 | 保持；选择集持久化仍开放 |
| 逐面材质 | 已做：多材质网格按面材质拆分并写材质表（TODO (1)） | 几何分段增多，tile 内几何更异质，`tileCost` 已带材质权重 | 保持 |

## 9. 设计草案：最小 GPU 两阶段遮挡救援

**目标**：pass 1 绘制后用本帧深度重建 HZB，仅对 Hi-Z 拒绝的候选 tile 复测并补画，消除“过期金字塔误剔”的空洞，而不改变 pass 1 的命令内容。

**已有构件（已验证）**
- `hiz_retest_build.comp.glsl`：从 `tileVisible`/`tileActivation` 的拒绝集合生成 GPU 紧凑列表 `[count, tileId...]`（binding 13）。
- cull shader 的 `uRetestOccluded` 复测路径与 `--hiz-retest-max` 上限。
- 深度捕获与金字塔重建（`updateHiZ`）。
- 证据（2026-12-08）：`--hiz-retest --validate --all-tiles` 在 `occlusion_walls_tinytiles`（768 tiles）输出 `rejectedDispatchCap(gpuCountInSsbo)=768`，cull-outputs/hide-instance 均 PASS；stress_310k 为 303。

**最小实现（opt-in `--hiz-rescue`）**
1. Phase A（现有）：reset → tile cull → instance cull → gather → MDI pass 1。
2. Phase B：捕获 pass 1 深度，重建最大深度金字塔。
3. Phase C：用新金字塔对候选列表复测（复用 `uRetestOccluded`），把“现在可见”的 tile 写入救援列表。
4. Phase D：对救援列表跑一次受限 cull，写入**独立的救援命令集**；随后第二次 MDI 绘制。

**需要的结构改动**
- 每个 ring slot 增加救援命令/计数缓冲（`commandSsboRescue[8]`、`countSsboRescue[8]`，pick 同理），或把 slot 缓冲加倍并用 `uCommandBase` 偏移区分两段；reset shader 只在救援启用时清零救援段。
- cull 增加 `uCommandBase`/`uRescueList` 绑定，使救援复测写入救援段而不覆盖 pass 1。
- viewer 帧循环顺序改为：draw pass 1 → updateHiZ → rescue cull → draw pass 2 → HUD/present（当前 updateHiZ 在 render 之后，需要拆开 render）。
- 救援段复用同一 VAO/索引，深度测试去掉重复（LEQUAL，同深度不写）。

**验收标准**
- `--validate`（救援关）与基线一致；救援开时 `cull-outputs` 自洽（visible 与 submitted 匹配），`hide-instance` 允许与基线不同但需有解释。
- `--frame-hash`：救援关逐位等于基线；救援开允许不同（补画了被误剔的几何，正是目的）。
- 遮挡资产上统计 rescued tiles > 0（HUD/日志计数），且 fps 不低于目标。

**风险**：第二段命令缓冲与 reset 路径易与既有 ring 语义冲突（参考第 39 轮 binding 别名回归）；建议先在单个 ring slot 上验证，再全量开启。

**实现前发现的架构约束与路线决定（2026-12-08）**：主绘制走 per-instance attribute gather 路径，顶点数据来自 `gatherSsbo`，而 gather 按 compact-list slot 写入。救援实例如果复用 pass 1 的 compact list（`counts[g]` 的 slot 区间），会覆盖已有条目。**决定采用路线 2（追加 + 重跑 gather）并加一个关键简化**：
- 救援计数段 `counts[G..2G)` 在 pass 1 之后从 `counts[0..G)` 复制（GPU 侧 glCopyBufferSubData，G 个 uint）；
- 救援 cull 的 slot 从 pass 1 计数继续，因此 compact list 只是追加，`gather` 重跑后救援条目就位；
- 救援命令的 `baseInstance` 写为 `geomOffset[g] + pass1Count`、`instanceCount = rescueIdx + 1`，所以第二次 MDI 只读救援条目，不会重画 pass 1。

**已完成（2026-12-08）**：命令/计数布局扩展。`commandSsbo` 每槽从 `2G+1` 扩到 `3G+1`（`[2G+1..3G+1)` 为救援三角形），`countSsbo` 从 G 扩到 2G；`reset.comp.glsl` 按数组长度自动清零新段，`patchCmdBuf` 同步几何 slab 重映射。gates 6/6、frame-hash 不变。剩余：`uCommandBase/uCountBase` 着色器写入、救援列表 dispatch（pass 1 后、HZB 重建后）、第二次 MDI 与 gather 重跑。

## 11. 调度策略调研（2026-12-12）

来源分三类：成熟工业实现（CesiumJS 3D Tiles、Sparse Virtual Textures）、
经典论文（Hoppe 的 view-dependent PM）、以及本仓库自己的测量与负结果。
每行给出“我们对应什么 / 预期收益 / 风险 / 证据”。

### 11.1 已有且已验证
| 策略 | 对应实现 |
|---|---|
| 屏幕空间误差/面积优先 | P=f(V,A,D)，面积主键 + 中心次键 |
| 遮挡引导排序（不丢弃） | Hi-Z mask 两趟 + rescue |
| 帧预算反馈（AIMD） | BudgetController → 每帧预算 + sustained cost cap |
| 成本加权预算 | 三角形成 + 材质权重 |
| 可见集驱逐 | 策略 B（屏内低优先级按尾部驱逐 + 30 帧冷却） |
| 驻留/分页 | 实例 chunk 池 + 页表 LRU、几何 slab、纹理层 LRU |
| 预测性预取 | `PrefetchVirtualMemory`（最多 8 个 tile 范围） |
| 跳变检测 | JumpBurst |

### 11.2 候选策略（按“证据强度 × 预期收益 / 风险”排序）

1. **实例加载排序缓存（已实现）**：`inst_sort` 在 77.5k tiles 静态场景占
   1.27 ms/帧（约 17% CPU）。四个输入（激活集、Hi-Z mask、调度优先级、眼位）
   逐字节比较不变时复用上次顺序 → 实测 **1.27 → 0.13 ms**。
   证据：`--profile-log`（stress_tinytiles）。风险低。
2. **GPU 反馈的像素覆盖度**（已实现两版，§110/§122）：第一版用 Hi-Z 可见
   代理盒数（0–8，打包进 tileVisible 的 bit 8–15），occlusion_walls_proxy
   cov 0.1526 → 0.1741。第二版（当前默认）改用剔除后实际绘制实例数
   （`tileDrawn` 缓冲 + 同一 8 槽回读环），cov **0.75 → 0.90（+20% 相对）**，
   fps 不变。`--coverage-source proxy` 回退旧信号，`--no-coverage-priority`
   关闭权重。
3. **内容 AABB 代替 tile AABB**（评估后不做，§123）：TileRecord 的 AABB 已
   是成员几何 AABB 变换后角点的并集（第 28 轮 `expandInstanceAabb`），没有
   可去掉的膨胀；剩余高估是盒内空区，已由遮挡代理盒处理（4x4x4 变体实测无收益）。
4. **移动期请求裁剪**（来源：Cesium `cullRequestsWhileMoving`）：按相机速度/
   tile 尺寸比值跳过“到达时已离屏”的加载。我们已有导航期在离屏 tile 处
   `break`，可再加“预测离屏”跳过。预期收益小；风险低。
5. **兄弟 tile 预取**（来源：Cesium `loadSiblings`）：激活某 tile 时顺带加载
   同行低优先级邻居，减少边缘缺块。代价是 IO 占用。风险低。
6. **后台并行排序/双缓冲**（已否决并删除，§111/§120）：Taskflow 后台排序 + 次帧
   消费在运动帧无收益（实测 1.2181 ms vs 走顺序 0.1453 ms）。保留的是
   **O(T) 走调度器已有的 `tileOrder`**：运动帧 `inst_sort` 0.5272 → **0.1451 ms**
   （−73%），无陈旧、无线程。
7. **层级 tile 树 / 增量激活**（来源：3D Tiles 的树遍历）：当前是扁平 Morton
   网格 + 全量排序。百万 tile 资产已生成并实测（§124）：1.25M tiles 时
   `sched` **7.78 ms/帧**、`inst_sort` 2.94 ms，约占 16.7 ms 帧预算的一半
   ⇒ 该优化现在有测量依据。低风险版已落地（§125）：只对视锥内 tile 重排，
   interior 视角 `sched` 5.859 → **3.915 ms（−33%）**，fit 视角走原路径。
   层级 cell-first 走法也已实现（`--hier-activation`，§128）：再降 20–30%
   （4.07–4.93 → 3.21–3.63 ms），默认仍关。
8. **选择/隔离感知调度**（已实现，§109）：选中 tile 先激活并从驱逐中保护；
   `sel=` 遥测。实测同 cap 下选中 tile 39→40（保护后两者都到 40/136）；
   离屏 fps 噪声太大，不下结论。
9. **渐进分辨率**（来源：Cesium progressiveResolution）：交互期半分辨率。
   已被证据否决：S1 是顶点受限（§44 分辨率扫描 fps 不变）。风险低但无收益。
10. **SSE 松弛（foveated）**：无 LOD，等价于中心次键/延迟；foveated deferral 已实现、实测无收益并删除（§120）。
11. **Ancestor fallback**（Cesium 在子 tile 未加载时选择已加载祖先）：
    需要 LOD 或多级内容，当前每个几何只有一份内容，不可用。
12. **Skip LOD / 父子同时绘制**：需要 LOD，已明确不采用。
13. **持久线程组 / GPU 端调度**：cull GPU 仅 0.1–0.7 ms，不是瓶颈。
14. **预取策略**（速度预测与兄弟预取均已实现并实测，均回退）：
    速度对齐无差异（§126，S1 48/48；310k 117–120 vs 117–120）；
    兄弟预取（tileId+1）反而降低命中（§129，S1 48→44；310k 122→110–113），
    因为 8 个预取名额更适合留给优先序头部。mmap 缺页便宜，命中计数保留。

### 11.3 已否决（有证据）
- LOD / mesh shader / 渐进分辨率 / foveated SSE 松弛（无 LOD 语义）。
- 子 tile 激活（§72 尝试回退：收益被 cull 派发开销抵消）。
- 驱逐 headroom（§103：p99 无改善）。
- 后台 DMA worker（实测无重叠窗口）。
- 每实例 Hi-Z（细管几乎不剔）。
- 64 代理盒（drawn/fps 不变）。

### 11.4 参考
- CesiumJS 3D Tiles 遍历：`Cesium3DTilesetTraversal.js`、`Cesium3DTilesetBaseTraversal.js`、
  `Cesium3DTilesetSkipTraversal.js`、`Cesium3DTile.js`（`updatePriority`/`isPriorityDeferred`/`getScreenSpaceError`）
  <https://github.com/CesiumGS/cesium/tree/main/packages/engine/Source/Scene>
- Cesium 3D Tiles 规范 <https://github.com/CesiumGS/3d-tiles/tree/main/specification>
- Sean Barrett, Sparse Virtual Textures <https://silverspaceship.com/src/svt/>
- Hoppe, Progressive Meshes (SIGGRAPH 1996) <https://doi.org/10.1145/237170.237216>
- Hoppe, View-Dependent Refinement of Progressive Meshes (SIGGRAPH 1997)
  <https://doi.org/10.1145/258734.258843>
- Karis et al., Nanite (SIGGRAPH 2021)
  <https://advances.realtimerendering.com/s2021/Karis_Nanite_SIGGRAPH_Advances_2021_final.pdf>
- 本仓库证据：`BENCHMARK.md` §44/§58/§72/§96/§103/§107。

## 12. C++ 桌面端大场景调度调研（2026-12-13）

目标：只看 **C++ 桌面** 的高星方案，判断哪些调度策略值得吸收。
（Web 端来源 Cesium / nanite-webgpu / Potree / deck.gl 的结论见 §11。）

### 12.1 OpenSceneGraph - `osgDB::DatabasePager`（我们的依赖，C++ 桌面）

来源：<https://github.com/openscenegraph/OpenSceneGraph/blob/master/include/osgDB/DatabasePager>

源码里可确认的机制：
- **分线程读队列**：文件与 HTTP 两条 `ReadQueue`，请求按优先级排序。
- **请求合并与过期**：`DatabaseRequest` 记录首次/最近一次请求的帧号、时间戳、
  优先级、请求次数；`isRequestCurrent(frame)` 只保留最近一帧仍被请求的项，
  `pruneOldRequestsAndCheckIfEmpty()` 定期清理。
- **两段式流水线**：`_dataToCompileList` → `_dataToMergeList`，配合
  `IncrementalCompileOperation` 把 GL 对象编译与合入分摊到多帧。
- **常驻上限与过期**：`setTargetMaximumNumberOfPageLOD()`，按“最后可见时间”
  驱逐不再活跃的 PagedLOD。
- **延迟统计**：`getMinimumTimeToMergeTile / Maximum / Average`。

对我们的映射：实例 chunk 上传队列 ≈ ReadQueue，PBO→SSBO ≈ 合入，
`--chunk-load-budget` ≈ 合并预算，实例池 LRU ≈ PagedLOD 过期。
**可吸收**：①“上传→可见”延迟统计（我们现在只有 uploads/fenceDone）；
②请求按最近帧号过期（我们每帧重建，天然合并）。
**不适用**：IncrementalCompileOperation 的 GL 编译分摊（我们一次性建缓冲）。

### 12.2 其他 C++ 桌面方案

| 项目 | 规模 | 与调度相关的点 | 是否值得吸收 |
|---|---|---|---|
| **OpenSceneGraph** | ~1.5k★ | DatabasePager（上） | 部分（延迟统计） |
| **Godot** | ~90k★ | 已读源码 `renderer_scene_occlusion_cull.h`：CPU `HZBuffer`（mip 链）+ AABB 八角投影出屏幕矩形、按屏幕对角线选 mip、最多采样 512 texel；**遮挡超时**：对象在最后一次可见后再保留 9 帧，避免抖动导致闪烁 | **遮挡滞回已吸收**（`--occlusion-hold`��默认 9）：1M/S1 实测中性（evicted 316/317、325/324），遮挡夹具 `occlusion-deferred` 1→0、fps 296→314 |
| **Filament** | ~18k★ | 已读源码 `filament/src/details/View.h`：`Culler::result_type` 可见性位掩码、`partition()` 把可见项压到 SoA 前部、`prepareVisibleRenderables(js, frustum, …)` 在 JobSystem 上并行剔除、`mCullingCamera` 与 `mViewingCamera` 分离、动态分辨率由 `PIDController` 驱动 | 分区/压紧 = 我们的 compact list；并行剔除已测（内存带宽受限）；**PID 动态分辨率**是可借鉴项（我们的自适应缩放是阈值启发式） |
| **VTK** | ~13k★ | 已读源码 `Rendering/Core/vtkLODProp3D.h`：每 LOD 实测渲染时间，按 `AllocatedRenderTime`（由目标更新率与屏幕覆盖推出）选级；拾取用单独的 LOD（`GetPickLODID`）；渲染中止时 `RestoreEstimatedRenderTime` | 时间预算选级 ≈ 我们的 cost cap + BudgetController（已用实测 GPU 时间反馈）；拾取独立分辨率我们已有 |
| **OpenUSD / Hydra** | ~5k★ | 已读源码 `pxr/imaging/hd/renderIndex.h`：扁平化 prim 索引 + `HdChangeTracker` 脏标记 + `HdDirtyList` 两阶段 `SyncAll()`（先同步数据再同步 rprim）；`GetDrawItems(collection, renderTags)` 汇总；TBB `_ConcurrentDrawItems` 并行收集；场景索引通知批处理（`NoticeBatchBegin/End`）；24-bit prim id 压缩回收 | 脏标记/增量同步 ≈ 我们的“输入不变则跳过”；通知批处理 ≈ 延迟提交；并行收集我们试过（带宽受限）；prim id 压缩 ≈ tile id 空间 |

### 12.3 结论：可吸收的清单

1. **上传延迟统计**（OSG 风格）已落地：`InstanceResidencyManager` 新增
   `queuedTick` 与 `latMin/latAvg/latMax`，chunk 首次被请求时打时间戳，
   分到槽位时结算，随 `[inst-residency]` 输出。实测：1M 管网默认与
   `--instance-pool-slots 2 --chunk-load-budget 1` 下均为 0 帧排队延迟
   （队列很少等待），说明当前 IO 预算不是瓶颈。
2. **请求按帧号过期**：我们每帧从活跃集重建队列，已等价。
3. deck.gl 的 `debounceTime`（相机稳定后再发请求）与我们测过的移动期裁剪同类，
   已实测无收益（§121）。
4. 其余（LOD / 渐进细化 / 遮挡光栅化）要么已被你否决，要么我们的 GPU Hi-Z
   已覆盖。

并行方式：本轮是纯调研，无代码分支，因此未开 worktree；若同时实现上述两项，
可用 worktree 并行（每项独立验证后再合并）。

### 12.4 后续可吸收项（按价值）
1. **PID 动态分辨率**（Filament）：把 `--render-scale auto` 的阈值控制器换成
   PID（已有 p90 窗口输入，替换控制律即可），预期更平滑、少振荡。
2. **遮挡滞回**已做（Godot 式 9 帧），在真实资产上中性、在遮挡密集资产上有小收益。

## 10. 变更记录（简）

- 2026-12-08：从代码与既有文档整合为本文；待办改为在 `TODO_REMAINING.md` 单点维护；新增 §8 上层能力跟踪表；§9 记录最小 GPU 两阶段救援设计草案。