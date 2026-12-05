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
| 准备（细分、清理、拆分） | `fbx2fvm` 提取 + 量化（ufbx）+ 网格整形（退化剔除 + 绕序统一，第 7 轮） | 基本对齐——网格拆分（大网格先流形/空间拆分）仍缺 |
| 加载（流式、异步 IO） | mmap 零拷贝整文件 | 不同路线——见 4.5 |
| 扁平化（实例列表、BVH） | 扁平实例表 + 空间 tile 表（Morton → 第 7 轮物理网格分桶） | 已对齐 |
| 剔除——视锥 | GPU compute 两阶段（tile AABB 预 pass + 逐实例）+ CPU 外部掩码通道 | 可用，尚无层级 |
| 剔除——优先级/预算 | 随视点 tile 排序 + 自适应实例预算 + `--target-fps`（第 7 轮） | 已对齐（对应 Guarantee Frame Rate） |
| 剔除——遮挡 | CPU 软件光栅化器（4.3，第 5 轮落地）+ tile 掩码直通 GPU 管线 | 机制可用——增益依赖物理网格分桶（第 7 轮落地后复测） |
| 简化（VBO 池） | `glMultiDrawElementsIndirect`，1 次 draw call | 已超越 Navisworks |
| 顶点（烘焙变换） | `gl_BaseInstance` + 顶点着色器反量化 | 已超越 Navisworks |
| 交互（选择/隐藏/属性） | 1x1 pick FBO、隐藏/恢复、扁平属性查询 | 基本达到对齐 |

## 2. 能力对齐矩阵

| 能力 | Navisworks | fbxViewer 现状 | 差距 / 行动 |
|---|---|---|---|
| 场景扁平化 | 语义树 -> 扁平实例列表，二者分离保存 | 由 FBX 节点生成的扁平实例表 | 已对齐；属性树保留在 CPU 侧 |
| 实例化 | 转换/追加/加载/保存时"合并重复项" | 几何去重已落地（3.3，2026-12-04）：量化内容哈希合并字节级重复网格；stress_multigeom 64 网格对象 → 8 唯一几何体 | 已对齐 |
| 逐实例空间数据 | 每个实例带 bbox，其上建 R-tree | 物理 Cell 网格分桶 + Morton 排序 + 每 tile AABB（第 7 轮；此前为归一化 Morton-chunk，对场景长宽比不可见） | 已对齐；R-tree 层级为后续可选 |
| 视锥剔除 | CPU BVH 遍历 | GPU 两阶段（tile AABB + 逐实例） | 已对齐 |
| 帧预算 | 期望 fps 的优先级遍历，超出预算即停 | 随视点排序 + 实测帧时的自适应实例预算 + `--target-fps`（第 7 轮） | 已对齐 |
| 遮挡剔除 | CPU 软件光栅化器，最高 3x | CPU 保守光栅化器（160x90 远深度缓冲）+ tile 掩码直通（第 5 轮落地）；tile 分桶物理化后复测增益（第 7 轮） | 复测中；GPU Hi-Z 为 P2（4.4） |
| 逐实例颜色/透明度 | 逐构件颜色、透明度覆盖 | 新增 `kSectionInstanceColor`（RGBA8/实例，第 7 轮）；颜色取首个材质，透明为近似混合（无排序） | 部分对齐——逐面材质色、排序透明为后续 |
| 光照与显示模式 | 完整渲染/着色加边/线框/单色等 | 单一着色模式 + 双面光照（第 7 轮 `gl_FrontFacing`）；背面剔除按 header 标志自动启用 | 着色加边需边表（3.2 后续），显示模式为后续 |
| draw 合批 | CPU VBO 合并并烘焙顶点 | 1 次 MDI 调用，无顶点拷贝 | 已完成——不照搬其方法 |
| 渐进式显示 | 导航时预算降低细节 | 随视点 tile 激活 + 自适应预算 + Navisworks 语义对齐（4.2，2026-12-04）：交互时几何永不消失，仅钳制流入预算；优先级 P=f(D,A) 角尺寸排序 | 已对齐 |
| 加载 | 懒加载块、预测性 IO、常驻 stub | 整文件 mmap，0.3 ms | mmap 是本地快速路径；out-of-core 稍后（4.5） |
| 属性 | 按遍历顺序的 64KB 块 | 属性 blob 已随 tile 顺序置换 + propertyId 重写（3.4，2026-12-04），source_mesh 自检保障配对 | 已对齐——out-of-core 分页就绪 |
| 选择/隐藏/隔离 | 树语义、隔离集 | 单实例拾取 + 隐藏/恢复 | 后续做选择集 / 子树隐藏 |
| 剖切 / 测量 / 碰撞 | 产品功能 | 无 | 超出渲染器基准测试范围 |

## 3. 转换器路线图（fbx2fvm）

### 3.1 空间 Morton tile + tile AABB 表（P0——已于 2026-12-03 落地；第 7 轮修订为物理 Cell 网格分桶）

- 第 7 轮修订：归一化 Morton（三轴各自拉伸到同一 bit 深度）对场景
  长宽比不可见，是遮挡剔除零增益的结构性根因；改为按场景体积反推
  近立方 cell 尺寸、轴分辨率正比物理长度后再 Morton 编码
  （`--legacy-morton` 保留旧路径 A/B）。以下为原 3.1 落地记录。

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

### 3.2 网格整形（P1）——绕序统一 + 退化剔除已于第 7 轮落地（2026-12-04）

- 已落地：转换器对每个三角形按着色法线统一绕序（几何法线 dot 着色
  法线 < 0 时交换两角），剔除零面积退化三角形（相对最长边的 epsilon）；
  统计输出 `conditioning: degenerate/flipped`。Header 新增标志位
  `kFlagWindingUnified` / `kFlagHasMirrored`，viewer 据此自动启用背面
  剔除（镜像实例场景豁免——负 scale 翻转屏幕空间绕序，逐实例剔除
  无法在单次 MDI 内表达）；fragment 着色器 `gl_FrontFacing` 双面光照
  兜底。
- 尚缺：大网格拆分（先流形拆分再空间拆分），使真实 CAD 资产上的
  tile 保持细粒度。
- 边表与「着色加边」仍为本小节的后续大项（转换器邻接分析 + 边段）。

### 3.2a 逐实例颜色（第 7 轮新增，格式升级）

- 格式：`kSectionInstanceColor = 11`，每实例 4 B RGBA8（r 低字节，
  sRGB 编码），可选段——旧构建器不写该段时文件与其余部分字节兼容；
  viewer 对段尺寸不匹配按缺省处理（不拒绝加载）。
- 转换器：颜色取实例首个材质的 base_color（ufbx，回退 legacy
  diffuse），按实例序写入并在 tile 重排时同步重排；属性新增
  `color = r,g,b,a` 三元组；`--no-colors` 跳过。
- viewer：颜色 SSBO 直传（零转换），顶点着色器 sRGB→线性解包，
  fragment 按实例基色着色；alpha 混合（SRC_ALPHA），近似透明无排序
  为已知 v1 限制（深度写入保持开启）。

### 3.3 几何去重（P1）——已于 2026-12-04 落地

- 已落地：量化后按内容哈希（FNV-1a over positions/normals/indices +
  量化帧 min/extent）分桶，桶内**逐字节精确比较**决定合并（哈希仅缩小
  候选集）——合并前提是量化帧一致，否则解码结果不同。重复网格合并为
  单一 geometryId 供实例共享，正是 Navisworks 的"合并重复项"。
- `--no-dedup` 保留恒等路径供 A/B；无重复资产输出与旧构建器一致。
- 实测：stress_multigeom **64 个网格对象 → 8 个唯一几何体**
  （2016 顶点副本丢弃）；ferrari/stress_310k/test10 无重复，输出不变；
  更少几何体 → 更少 indirect 命令 → 更少浪费槽位。
- 门禁：fvm_sanity excess 0.00；validate cull-outputs + hide-instance
  PASS；pick-test 命中；benchmark 与去重前持平。
- 顺带修复：viewer validate 的 hide-instance 门禁在流式激活未完成时
  会被两次计数间的新激活污染（expected 可见数错位）——validate 现在先
  把激活排空到完成再建立基线。

### 3.4 属性 blob 分组（P2）——已于 2026-12-04 落地

- 已落地：属性 blob 在 tile 重排与 tile 内几何分组**之后**按最终实例序
  置换，每个 propertyId 重写为新位置——属性与其实例在文件里同序，
  out-of-core 构建可以把属性 blob 与所属 tile 一起换页，无需维护
  pre-tile-order 侧表。
- 永久自检：置换后逐实例校验记录内 `source_mesh` 值 == 该实例
  geometryId 的几何名（不匹配即转换失败 exit 4），防止未来改动破坏
  实例/属性配对。
- 旧式 `--tile-size 0` 路径不重排，行为与历史版本一致。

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

### 4.2 随视点的渐进式调度（P1——已于第 7 轮落地，2026-12-04）

- 已落地：`ProgressiveScheduler::update(const float eye[3])` 按
  eye→tile AABB（钳点）平方距离升序激活；eye 移动超过场景对角线
  5% 时重排（已激活 tile 单调保留，重排只影响未来预算的分配顺序）；
  无 tile 表的旧式文件回退按桶质心距离。
- 帧预算控制器（viewer 侧，AIMD）：`--target-fps <n>` 给出帧时限，
  实测帧时超时限 10% → 预算 ×0.8（下限 256），低于时限 75% 且调度
  未完成 → 预算 ×1.25+1（上限 500k）；对应 Navisworks
  "Guarantee Frame Rate"。HUD 显示调度进度与当前预算。
- tile 分桶同期从归一化 Morton-chunk 改为物理 Cell 网格（见 3.1 修订
  与第 7 轮记录），使「最近优先」具备空间意义。
- **Navisworks 语义对齐（2026-12-04，commit 40695fa）**：修正第一版
  "交互降载"的偏差——旧的 interactiveCap 在拖拽时把渲染集截成
  eye-nearest 子集，远端构件从部分视角消失（非 Navisworks 行为）。
  现在交互时**几何永不消失**：激活掩码单调且每帧全量渲染，输入后
  300ms 仅把"流入预算"（每帧新激活实例数）按 GPU headroom 钳到
  1024–4096（第 22 轮，2026-12-05；此前写死 1024），AIMD 在两种
  regime 照常调速；静止后钳制解除、全速收敛。对应
  `NAVISWORKS_PIPELINE.md` §3 的原则："控制每帧的工作量，而不是
  简化模型"。
- **优先级对齐 P=f(D,A)（2026-12-04，commit 10a93cc）**：激活排序键
  从纯距离升级为角尺寸（tile AABB 半对角/钳点距离，交叉相乘比较），
  对应 §4.1 优先级遍历——流入预算优先花在屏幕投影大的 tile 上；
  内部 tile 最先、旧式桶回退距离序、id tie-break 保持确定性；
  5% 迟滞重排不变。

- **优先级对齐 P=f(D,A,V) 与逐帧遍历（2026-12-04，本轮修复）**：
  上一版的角尺寸排序只实现了 D、A，且激活游标单调前进，与"每帧按
  优先级重新遍历"的语义冲突。实测症状：把视角转到模型另一侧，
  新视角的 tile 被重排到队首，但游标已经越过它们，预算继续流向
  旧位置的后续 tile，该区域长时间不加载。三处修正：
  1. **V 项**：`setViewProjection()` 从同一 viewProj 提取 6 个
     Gribb-Hartmann 平面（与 `tile_cull.comp.glsl` 同语义），完全在
     视锥外的 tile 优先级记为 0——导航时（`setBackfill(false)`）遍历
     在第一个 0 优先级 tile 处停止，不再为离屏几何花预算；相机静止
     300 ms 后 `setBackfill(true)`，遍历继续并按序回填全模型
     （§3 "相机静止时回填缺失细节"）。
  2. **A 项改为真像素面积**：把 tile AABB 的 8 个角点投影到像素空间，
     取屏幕包围矩形面积；跨越相机平面的 tile（相机在内部）按最大
     优先级处理，8 个角全在 w<=0 一侧则记为 0。
  3. **去掉游标**：每帧从排序队首重新遍历，已激活 tile 只做布尔跳过，
     预算只统计新激活实例。O(T) 扫描对 9766 个 tile 可忽略，换来
     "转向哪里，哪里先加载"的正确语义。
- 同时修复：`lastInputTime` 曾把每帧的 `FRAME` 事件当作输入，导致
  "交互中"永不结束、预算长期被钳在 1024/帧（10M 实例实测 18k/s）；
  改为只认 PUSH/RELEASE/DRAG/SCROLL/DOUBLECLICK/KEY 事件后，静止时
  恢复到 4096/帧（10M 实测 74k/s，快 4 倍）。
- **模拟操作遥测（第 16 轮）**：`--motion-test` 固定时间轴 + `[sched]` 4 Hz
  日志 + `tools/analyze_sched_log.py`；实测运动阶段 eff=1024、
  visible/active 0.90–0.96，静止恢复 4096；瞬移突发 60 帧使新视角
  填充快 8.5 倍（BENCHMARK §23）。
- **激活掩码 1024 上限（第 11 轮修复）**：`tileActivationSsbo` 长期固定
  1024 项且着色器只对 `tile < 1024` 门控，tile 数超过 1024 的模型
  （所有大场景）**完全没有渐进式流式**——10M 档激活 17.7 万却绘制 862 万。
  现按 tileCount 分配并全量上传（9766 tile ≈ 39 KB/帧），着色器去掉上限；
  实测流式期间 visible 严格跟随 active、稳定 60 fps（BENCHMARK §18）。

### 4.3 CPU 软件遮挡剔除（Navisworks 式对照实现）——**已删除（第 21 轮）**

> 第 20 轮审查用深度哈希证明该实现会过度剔除（丢几何），第 21 轮连同
> CLI/env/管线钩子整体删除；GPU Hi-Z 是唯一的遮挡路径。以下为实现记录。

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
  → **已落地（第 7 轮）**：转换器默认物理 Cell 网格分桶（按场景体积
  与 tile 数目标反推 cell 尺寸，轴分辨率正比于物理长度），
  `--legacy-morton` 保留旧路径供 A/B。遮挡增益复测见 BENCHMARK.md
  第 7 轮记录。
  → **auto 模式（第 12 轮）**：`--tile-size auto` 按 ~8192 tile 目标取
  2 的幂（夹在 [16,4096]）；墙体场景自动得到 16（7500 tile，与手工调优
  一致），S1 16.6k 实例得 16（1041 tile），10M 得 1024。见 BENCHMARK §19。
- CPU 成本实测（160x90）：0.04 ms/帧（6 tile）～ 7 ms/帧（303 tile
  近景相机，tile 投影大时探针/写入面积增大）；全景远景约 1.2-2.8 ms。
  优化空间：探针增量边函数已落地（乘法全消），进一步需 Hi-Z 分级。

- **提交顺序（2026-12-04，第 9 轮审阅结论：保持近→远）**：
  `NAVISWORKS_PIPELINE.md` §4.2 写的是"让最大的遮挡物先被提交"，但那是
  针对**最近深度 z-buffer**（顺序无关，大遮挡物先画可提高早期覆盖率）。
  本实现是**最远面深度缓冲**（zMax，保守剔除）：先提交远处大 tile 会把
  该像素的 zMax 抬高，后续近处 tile 的 zMin 更小、不会写入，缓冲区停留
  在远深度，中间层 tile 反而漏剔除——顺序敏感且"大优先"会降低命中率。
  实测也支持这一点：分层墙体场景（t16，7500 tile）近→远剔掉 83%，
  改为面积序后剔除率下降。**故保留近→远，并在 `occlusion.h` 注明
  与 Navisworks 的差异原因**，不改排序。

- **过载旁路（2026-12-04，第 9 轮落地）**：§4.2 第 4 条"遮挡队列满时
  绕过剔除器"在本实现中的等价物。CPU 遮挡没有队列，瓶颈是每帧成本：
  `--occlusion-budget-ms <f>`（默认 3.0）超过预算即跳过 compute 且**不**
  调用 `setExternalTileMask`（cull() 退回 GPU phase 1），连续旁路 120 帧
  后再探测；HUD 的 Tiles 行标注 `bypass`，结束时打印旁路次数。
  实测 7500 tile 场景 5.8 ms/帧 → 每 3 s 仅 2 次探测、帧时稳定 16.5 ms。
- **停用（2026-12-04，第 15 轮）**：隐藏 HUD 的画面对照显示该路径在默认
  视距丢 7.8%、近景丢 10.4% 像素（成片几何缺失），已在参数解析后强制
  关闭并打印告警。代码保留供复现，不进入渲染路径（BENCHMARK §22）。

- **遮挡参与调度（2026-12-04，第 9 轮落地）**：`NAVISWORKS_PIPELINE.md`
  §4.1 的 V 项包含遮挡。`ProgressiveScheduler::setVisibleTileMask()` 接收
  CPU 遮挡掩码，导航时（`_backfill == false`）掩码为 0 的 tile 在遍历中
  `continue` 跳过而不消耗预算；静止回填时照常加载。探针场景 3 验证：
  120 帧内被遮 tile 激活数 = 0，可见 tile 正常流入。

- **分桶粒度决定遮挡收益（第 9 轮实测）**：同一分层墙体场景
  （120k 实例、6 面墙、30 单位间距）：
  | tile 粒度 | tile 数 | cell | 遮挡剔除 | CPU |
  |---|---|---|---|---|
  | 1024（默认） | 118 | - | 0 | 0.97 ms |
  | 64 | 1875 | 19.5 | 0 | 4.39 ms |
  | 16 | 7500 | 12.3 | **83.3%**（6250/7500） | 6.16 ms |
  说明遮挡收益由 tile AABB 的深度分离度决定，而 tile 粒度同时决定
  流式激活粒度；默认 1024 是"流式平滑"与"遮挡收益"的折中，若目标是
  遮挡收益需按场景墙厚/间距调整 `--tile-size`。

- **实例 LOD（P0，第 18 轮立项）**：10M 默认视角 100% 实例 <2 px、
  64.9% <1 px；计划按屏幕尺寸分流 full/proxy 两个 compact 列表，
  proxy 用 8 顶点盒，目标顶点量降一个数量级（BENCHMARK §25）。

### 4.6 活跃集驱逐（P1，第 21 轮落地）

- `--max-active`（默认 4M，0=关闭）：离屏且 3 s 未可见的 tile 停用，
  可见 tile 永不驱逐（软上限）；近景 10M active 收敛到 4.00M，深度
  哈希与无上限一致（BENCHMARK §28）。
- 注意：只回收活跃集/绘制工作集，GL 缓冲仍为全量；显存回收属于 4.5。

### 4.4 遮挡剔除（P2）——GPU Hi-Z 第 10 轮落地，第 15 轮默认开启（2026-12-04）

- 第 15 轮起默认开启（`--no-hiz` 关闭）：10M 帧时 −18%、成本 0.016 ms，
  隐藏 HUD 画面对照 0.00% 差异（10M）/ 0.47%（S1，边缘 AA）。

- 实现（`--gpu-hiz`）：绘制后 `glBlitFramebuffer` 拷贝默认帧缓冲深度到
  `DEPTH_COMPONENT24` → R32F **最大深度金字塔**（8 级）→ 下一帧 phase 1.5
  每 tile 投影 AABB、取矩形 2x2 采样的最大深度，`zMin > maxDepth` 判遮挡。
  未就绪自动回退 frustum tile pass；与 CPU 遮挡互斥（CPU mask 优先）。
- 前置修复：near 平面改为 `max(0.05, orbitDistance*0.01)`（原 0.1/9000
  把深度压到 `[0.9998,1.0]`）；修复 tile-size<128 时 phase 2 线程越界读
  下一 tile 的既有 bug（见 BENCHMARK §17.2）。
- 实测：10M 稠密场景剔 17.4% 实例、帧时 −17%（73.1→60.4 ms），金字塔
  0.016 ms/帧；稀疏墙体场景剔除 0——包围矩形含背景像素，`max` 被 1.0
  拉满，属 bbox 级 Hi-Z 固有短板（CPU 三角形光栅化在同场景可剔 83%）。
- 逃生通道：未就绪/被禁用时直接走原 tile pass；CPU 遮挡路径保留
  `--occlusion-budget-ms` 旁路（见 4.3）。
- 后续：按屏幕覆盖率自动在 Hi-Z 与 CPU 遮挡间选择；稀疏场景需 per-tile
  遮挡代理几何或实例级 AABB。
- **per-tile 代理几何（第 13 轮落地）**：转换器按 2x2x2 划分每 tile 的
  实例，写 8 个 `ProxyBox`（可选 section 12）；Hi-Z 逐代理测试，全部被遮
  才剔 tile。近景墙体 2055→1870 可见 tile（−9%），远景无遮挡关系时两者
  同为 0。旧文件无该 section 时自动回退 tile AABB（BENCHMARK §20）。
- **CPU 遮挡的过度剔除（第 13 轮发现）**：`--cpu-occlusion` 在分层墙体上
  报 83% 剔除，但隐藏 HUD 的截面对比有 9.1% 像素差异、前墙成条缺失——
  会丢几何。该路径标记 experimental，默认关闭；Hi-Z 同场景无差异。
  待修（怀疑同墙相邻 tile 的 box 体素互相判定）。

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
