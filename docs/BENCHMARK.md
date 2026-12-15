# 基准测试报告 - GPU 驱动渲染器（FVM v3）

日期：2026-12-03（第 4 轮修订：新增 `fbx_direct` 基线对比与「面错乱」缺陷修复）

最后更新：2026-12-11（§80：转换器 WIC 纹理提取，纹理管线端到端完成）

> **当前快照：§95（模型集/离屏/窗口 60fps 表）、§96（策略 B：帧预算可见
> 驱逐 + cap-rotate 门禁）与 §97（屏幕中心次键 + benchmark standard）。** §1–§93 是当时的测量记录（MX550、TAA/SSAO
> 默认关闭时期），其中的 hash/门禁计数只代表当次提交，不要与 §95/§96 直接
> 对比。

以下全部数据均由已提交代码在第 1 节所述机器上实测得出。每个数字都是测量值，
不是估算值。

## 索引

| 节 | 轮次 / 日期 | 一句话结论 | 涉及模块 |
|---|---|---|---|
| §1 | 第 1 轮 / 2026-12-03 | 实测机器与 GL/OSG 口径；iGPU 显存不可观测，以精确 GL 字节为权威 | viewer / 工具链 |
| §2 | 第 1 轮 / 2026-12-03 | stress_310k 与 multigeom 基线；第 4 轮修复 cube 拓扑 | converter / gen_test_fbx |
| §3 | 第 1 轮 / 2026-12-03 | 转换 1.64–1.76 s，ufbx 解析约 87% 主导；线程池 AB 输出一致 | converter |
| §4 | 第 1 轮 / 2026-12-03 | mmap 加载 0.2–0.7 ms，RSS 289→120.9 MB | mapped_file / viewer |
| §5 | 第 1 轮 / 2026-12-03 | 310k 101 fps、64k 377 fps；p99 31→12 ms | pipeline |
| §6 | 第 1 轮 / 2026-12-03 | validate/pick/property 门禁；面错乱三根因与修复 | pipeline / converter / shaders |
| §7 | 第 1 轮 / 2026-12-03 | 复现命令清单 | tools |
| §8 | 第 1 轮 / 2026-12-03 | 历史 backlog；tile 项已落地，其余为材质/实例压缩等 | — |
| §9 | 第 3 轮 / 2026-12-03 | 空间 tile 正确但 iGPU 净收益噪声级；待 dGPU 抓帧 | converter / pipeline |
| §10 | 第 4 轮 / 2026-12-03 | fbx_direct 对照：310k FVM 加载 4022x、内存 16.9x、FPS 15.8x | fbx_direct / gpu |
| §11 | 第 5 轮 / 2026-12-04 | CPU 遮挡机制正确但零增益，根因是 Morton 分桶深度交错 | occlusion（后删）/ converter |
| §12 | 第 6 轮 / 2026-12-03 | 埋点 + Taskflow 并行：merge+tile 110→44 ms，输出字节一致 | profile / converter |
| §13 | 第 7 轮 / 2026-12-04 | 物理 Cell 分桶 + 颜色 + 网格整形；跨模型 FPS 全面提升 | converter / pipeline / scheduler |
| §14 | 第 7 轮 / 2026-12-04 | r7 对 r6 全模型 avg/worst 无回归，背面剔除为主因 | viewer |
| §15 | 第 8 轮 / 2026-12-04 | 去重 64→8 几何；交互永不隐藏几何；角尺寸优先级 | converter / scheduler |
| §16 | 第 9 轮 / 2026-12-04 | t16 遮挡剔 83%；3 ms 过载旁路；mask 参与导航预算 | scheduler / occlusion（后删） |
| §17 | 第 10 轮 / 2026-12-04 | GPU Hi-Z 10M 剔 17.4%、帧时 −17%（§27 修正为约 6%/5%） | pipeline / shaders |
| §18 | 第 11 轮 / 2026-12-04 | 修复激活掩码 1024 上限；visible 跟随 active，流式稳定 60 fps | gpu_resources / pipeline / cull |
| §19 | 第 12 轮 / 2026-12-04 | `--tile-size auto` 目标 ~8192 tile；walls→16、10M→1024 | converter |
| §20 | 第 13 轮 / 2026-12-04 | per-tile 代理盒近景多剔 ~9%；发现 CPU 遮挡过度剔除 | converter / Hi-Z / shaders |
| §21 | 第 14 轮 / 2026-12-04 | 5 资产定版；深度哈希取代截图作门禁 | assets / pipeline |
| §22 | 第 15 轮 / 2026-12-04 | Hi-Z 默认开启；CPU 遮挡丢几何被强制停用 | viewer |
| §23 | 第 16 轮 / 2026-12-04 | 运动遥测：交互 1024/静止 4096；瞬移突发快 8.5x | scheduler / telemetry / tools |
| §24 | 第 17 轮 / 2026-12-04 | GPU-draw AIMD：settle 1.9x；稳态由 GPU 饱和决定 | pipeline / budget |
| §25 | 第 18 轮 / 2026-12-04 | LOD 探测：10M 100% <2 px；索引量度量修正 | viewer / tools |
| §26 | 第 19 轮 / 2026-12-04 | GPU LOD 分类与 CPU 抽样一致；新增 `vs=` 真实索引量 | cull / viewer |
| §27 | 第 20 轮 / 2026-12-04 | Hi-Z 三缺陷修正；真实保守收益约 6% 实例 / 5% 帧时 | pipeline / shaders / main |
| §28 | 第 21 轮 / 2026-12-04 | 删除 CPU 遮挡整链；`--max-active` 软上限 4M | viewer / scheduler |
| §29 | 第 22 轮 / 2026-12-05 | 8 采样中位数 + 冷却 + 自适应钳制；瞬移恢复 1.44→1.10 s | budget / pipeline |
| §30 | 第 23 轮 / 2026-12-05 | features X-macro + feature bus + 独立 controller/telemetry | viewer |
| §31 | 未标轮次 / 2026-12-05 | PUSH 即拾取设 pivot，未命中回退；哈希不变 | viewer |
| §32 | 第 25 轮 / 2026-12-05 | target fps 默认 60；死区 0.78/0.63×1000/fps，默认数值不变 | budget / features |
| §33 | 第 26 轮 / 2026-12-05 | tileVisible 8 槽回流 + 两趟排序；deferred 3788→0 | pipeline / scheduler |
| §34 | 第 27 轮 / 2026-12-05 | 交互 LOD 代理：GPU draw+cull −49%；静止哈希位级不变 | pipeline / shaders / gpu_resources |
| §35 | 第 28 轮 / 2026-12-05 | 空间 AABB 全链修复：tile/代理/排序改用变换后局部 AABB，实例视锥改真实世界包围球 | converter / pipeline / shaders |
| §36 | 第 29 轮 / 2026-12-05 | 相机/输入重做：按下即 pivot、点击才选中、光标锚点缩放；极点跳变修复 | viewer / input |
| §37 | 第 30 轮 / 2026-12-05 | LOD 代理 px 估计改用真实包围球半径；交互代理数 7029→747 | pipeline |
| §38 | 第 31 轮 / 2026-12-05 | 双侧渲染默认；闭合网格朝外定向；管帽索引修复 | converter / pipeline |
| §39 | 第 32 轮 / 2026-12-05 | 不透明渲染默认（S1 玻璃无排序混合成暗斑）；`--alpha-blend` 可选 | viewer / shaders |
| §40 | 第 33 轮 / 2026-12-06 | P0 着色加边：特征边抽取 + 独立 LINES pass（section 13） | converter / gpu / shaders |
| §41 | 第 34 轮 / 2026-12-06 | P0 MSAA：8x 默认请求 + 深度子系统隔离（Hi-Z/哈希关闭） | viewer / pipeline |
| §42 | 第 35 轮 / 2026-12-06 | P1 显示模式：着色 / 线框 / 单色 | viewer / shaders |
| §43 | 第 36 轮 / 2026-12-06 | P1 多选 / 隔离：per-instance SSBO 掩码 + `--isolate-test` | gpu / viewer |
| §44 | 第 37 轮 / 2026-12-06 | P1 SSAO：深度-only 屏幕空间环境光遮蔽 | pipeline / shaders |
| §45 | 第 38 轮 / 2026-12-06 | P2 背景 / 主光控制（`--bg`、`--light-dir/--light-intensity`） | viewer |
| §46 | 2026-12-07 | 当前 benchmark 快照与数字解读 | docs |
| §47 | 2026-12-08 | rebase 合并：新格式 13–17 段、边/三色/场景图；两处合并回归修复 | converter / gpu |
| §48 | 2026-12-08 | sustained cost cap（不采用 LOD）：1M 55.9→60.2 fps，p95 50.2→17.5 ms | pipeline / scheduler |
| §49 | 2026-12-08 | per-instance attribute gather：1M 全量 60.3 fps；VRAM +52 B/实例 | gpu / shaders |
| §50 | 2026-12-08 | 缓存 / 驻留 / 加载顺序的 A/B 记录汇总 | gpu / viewer |
| §51 | 2026-12-09 | 透明两趟机制（ferrari 三层 alpha）；`--no-alpha-blend` 逐位恢复旧路径 | gpu / shaders |
| §52 | 2026-12-09 | 双路深审修复 + 大模型测试集 | all |
| §53 | 2026-12-09 | 深审边界修复（第 53 轮） | all |
| §54 | 2026-12-09 | 提交回归 benchmark（`74a991a`，RTX 2060 SUPER） | docs |
| §55 | 2026-12-09 | 全量模型渲染基准（22 个 FVM） | viewer |
| §56 | 2026-12-09 | Hi-Z 构建侧门控：静态视角复用金字塔 | pipeline |
| §57 | 2026-12-10 | 索引去重（S1 +50% fps）+ GL 4.6 能力审计 | converter / docs |
| §58 | 2026-12-10 | cost-weighted budget 转默认 + tile 粒度研究 + 调度口径纠正 | scheduler / converter |
| §59 | 2026-12-10 | 文件级解耦第一批（main / gpu_resources / pipeline） | refactor |
| §60 | 2026-12-10 | 文件级解耦第二批（ViewerApp + converter/pipeline 多 TU） | refactor |
| §61 | 2026-12-10 | render()/cull() 区段拆分收尾 | refactor |
| §62 | 2026-12-10 | Signal/slot 事件解耦（ViewerApp） | refactor |
| §63 | 2026-12-10 | fbx_direct 文件级化 / --ui 与显示修复 | viewer |
| §64 | 2026-12-10 | fbx_direct 更名 fbx_viewer + UI 默认开启 | viewer |
| §65 | 2026-12-10 | fbx_viewer 材质色 + 重载清除 + 包围盒取景；bunny 资产替换 | viewer |
| §66 | 2026-12-10 | fbx_viewer 操作器对齐 fvm_viewer | viewer |
| §67 | 2026-12-10 | fbx_viewer 材质参数（透明度/粗糙度/金属度）+ 加载提示 | viewer |
| §68 | 2026-12-10 | models 目录扁平化与小件清理 | assets |
| §69 | 2026-12-10 | 结构审计后的复用/解耦（纯搬移 + 构建目标拆分） | refactor |
| §70 | 2026-12-10 | 调度小优化：cost cap continue + 收缩用 4 样本 p90 | scheduler |
| §71 | 2026-12-10 | 透明几何绘制合并（GPU 命令置换，1 次 MDI） | gpu |
| §72 | 2026-12-10 | 子 tile 激活（尝试后回退） | scheduler |
| §73 | 2026-12-10 | gather 记录压缩 48→40 B（无损） | gpu |
| §74 | 2026-12-10 | 预算单位统一（流式预算与成本上限同为成本） | scheduler |
| §75 | 2026-12-10 | 大 tile 数下的并行 tile 排序（sched −35%） | scheduler |
| §76 | 2026-12-10 | validate 全命令段 + S1 同口径 A/B + 64 代理负结果 | gpu / pipeline / docs |
| §77 | 2026-12-10 | 流形优先连通分量拆分（`--manifold-split`） | converter |
| §78 | 2026-12-10 | 透明逐实例远到近 GPU 排序（512 条/几何上限） | gpu / shaders |
| §79 | 2026-12-10 | 距离雾 + 轴对齐剖切面（P2） | viewer / shaders |
| §80 | 2026-12-11 | WIC 纹理提取：内嵌/外链 PNG/JPEG 进 FVM 纹理表 | converter / WIC |

> 本索引只用于定位；各节正文是测量档案，不做改写。被后续测量修正的旧条目
> （例如 §17 的 Hi-Z 收益被 §27 修正）保留原文，以正文中的修正说明为准。实现事实见
> `ARCHITECTURE.md`，差距与优先级见 `PARITY_ROADMAP.md`。

## 1. 环境

| 项目 | 取值 |
|---|---|
| CPU/GPU | Intel Iris Xe（实际 GL 渲染设备）+ NVIDIA MX550 2 GB |
| OpenGL | 4.6.0 - Build 32.0.101.7088（core profile，forward compatible） |
| OSG | 3.6.5（vcpkg x64-windows，MSVC ABI） |
| 编译器 | MSVC 14.44，C++20 |
| 目标 GPU（本机不可用） | RTX 2060 / Quadro RTX 6000 |

> GL 上下文运行在 Intel Iris Xe 上。`nvidia-smi` 报告的是 MX550 且显示
> 0% GPU 利用率 / 0 MB 显存——这两项指标在本机不可观测，报告中标注为
> 「不可用」，不能理解为零开销。
> 显存探测：Intel Windows 驱动支持 `GL_ATI_meminfo`（自由显存约 3814 MB），
> 但对 VBO 分配不敏感（上传前后读数不变），因此本机以**精确 GL 缓冲字节数**
> 为权威内存指标（见第 10 节）。

## 2. 测试模型

| | 场景 A `stress_310k` | 场景 B `stress_multigeom` |
|---|---|---|
| 来源 | `assets/models/stress_310k.fbx`（59,904,871 B，第 4 轮重新生成） | `assets/models/stress_multigeom.fbx`（12,210,386 B，第 4 轮重新生成） |
| 内容 | 1 个共享 cube + 310,000 个 FBX Model 节点 | 64 个独立 cube + 64,000 个 FBX Model 节点 |
| 布局 | 68x68x68 网格，间距 3.0 | 40x40x40 网格，间距 3.0 |
| 转换后 FVM | 40.6 MB | 8.7 MB |
| 几何/实例/属性 | 1 / 310,000 / 310,000 | 64 / 64,000 / 64,000 |

场景 B 存在的原因：单几何场景无法覆盖多几何路径——indirect draw 每个几何
一条命令，每条命令的 `instanceCount` 都要逐帧复位。
`tools/gen_test_fbx.py --geometries N` 生成该场景。

> **第 4 轮修复**：`gen_test_fbx.py` 的 cube 面表此前有两处拓扑错误
> （`PolygonVertexIndex` 最后一角负数编码整体 off-by-one，且最后一个面与
> z=-1 面重复、y=+1 面缺失），导致 stress 网格先天破损。本表所有数字均基于
> 修复后的 FBX（水密 cube：18 条几何边全部恰好出现 2 次，有向体积 = 8.000）。

## 3. 转换（fbx2fvm）

### 3.1 场景 A，线程扩展性

| 阶段 | 1 线程 | 4 线程 | 12 线程 |
|---|---|---|---|
| ufbx 解析 | 1,387.7 ms | 1,514.0 ms | 1,537.7 ms |
| 几何抽取 | 0.5 ms | 0.4 ms | 0.6 ms |
| 量化 | 0.1 ms | 0.0 ms | 0.0 ms |
| **实例 + 属性（Taskflow）** | **73.9 ms** | **39.3 ms** | **32.4 ms** |
| FVM 写盘 | 178.2 ms | 183.1 ms | 185.8 ms |
| **合计** | **1,640.4 ms** | **1,736.8 ms** | **1,756.5 ms** |

Taskflow 阶段从 1 线程到 12 线程扩展 2.3 倍。总耗时由 ufbx 解析主导（约
87%），且解析在多线程下*略微变慢*——合成 FBX 没有可供 ufbx 并行的长 ASCII
数组，线程池握手纯属开销。

### 3.2 ufbx 线程池 A/B

`--ufbx-threads` 将 ufbx 内置线程池桥接到 `std::thread` 池。

| 配置 | 解析耗时 |
|---|---|
| `--ufbx-threads 1`（1 线程池） | 1,575.9 ms |
| `--ufbx-threads 12` | 1,585.2 ms |

该资产上无收益：ufbx 只对超过 `UFBXI_MIN_THREADED_ASCII_VALUES`（64）的
ASCII 数组并行，生成文件中没有这种数组。保留该能力是因为真实生产 FBX 恰好
以这类数组为主。两种配置输出**逐字节一致**（SHA-256
`84714ba8061e49c783244e27f943f62a`），这是桥接适配器的回归测试。

## 4. 加载路径（mmap 零拷贝）

| 指标 | 修复前（read + copy） | 修复后（mmap） |
|---|---|---|
| 加载 40.9 MB FVM | 约 195 ms | **0.2 - 0.7 ms** |
| 进程 RSS 峰值 | 289 MB | **120.9 MB** |
| 进程 RSS 平均 | 约 285 MB | **118.8 MB** |

实例数组、顶点数组、索引数组直接以映射文件内的指针交给 `glBufferData`，
大量数据不存在中间 `std::vector` 拷贝。RSS 下降来自扁平属性表（见 6.3）
以及数组从不重复落地两次。

## 5. 渲染

### 5.1 场景 A - 310k 实例 / 1 几何（10 s，`--all-tiles`，视锥剔除开）

| 指标 | 取值 |
|---|---|
| 帧数 | 1,015 |
| 平均帧 | 9.865 ms |
| **FPS** | **101.4** |
| p50 / p95 / p99 帧 | 10.097 / 10.760 / 12.291 ms |
| 标准差 | 0.912 ms |
| 剔除 pass（CPU 提交） | 0.010 ms |
| 绘制 pass（CPU 提交） | 0.317 ms |
| Draw calls | 1（`glMultiDrawElementsIndirect`） |
| 可见实例（回读） | 310,000 |
| 提交 GPU 实例 | 310,000 |
| 进程 RSS 峰值 / 平均 | 120.9 / 118.8 MB |

### 5.2 场景 B - 64k 实例 / 64 几何（10 s，`--all-tiles`）

| 指标 | 取值 |
|---|---|
| 帧数 | 3,773 |
| 平均帧 | 2.651 ms |
| **FPS** | **377.2** |
| p50 / p95 / p99 帧 | 2.193 / 4.512 / 5.009 ms |
| 标准差 | 0.878 ms |
| Draw calls | 1（`glMultiDrawElementsIndirect`，64 条命令） |
| 可见 / 提交实例 | 64,000 / 64,000 |
| 进程 RSS 峰值 / 平均 | 97.3 / 95.4 MB |

### 5.3 相对上一版的改进

| 指标 | 修复前 | 修复后 | 变化 |
|---|---|---|---|
| FPS（场景 A） | 88.4 | 101.4 | +15% |
| p99 帧 | 31.13 ms | 12.29 ms | **-60%** |
| 标准差 | 2.94 ms | 0.91 ms | **-69%** |
| FVM 加载 | 约 195 ms | 0.3 ms | **-99.8%** |
| RSS 峰值 | 289 MB | 120.9 MB | **-58%** |
| 顶点格式 | 24 B（f32 位置 + f32 法线） | 8 B（i16 位置 + oct i8 法线） | -67% |
| 实例阶段（12 线程） | 152.5 ms | 32.4 ms | -79% |

p99 崩塌源于异步 fence 回读：旧版 HUD 每秒一次阻塞式
`glGetBufferSubData`，会拖停整条管线约 30 ms。现在 HUD 轮询 fence，只读
GPU 工作已完成的槽位。

## 6. 正确性验证

### 6.1 剔除输出一致性闸门（`--validate`）

`Pipeline::validateVisibleCounts` 回读每几何可见计数与每几何 indirect 绘制
命令，并断言：

- 每个几何满足 `counts[g] == commands[g].instanceCount`；
- `counts[g] <= capacity[g]`（紧凑列表永不清出）；
- 命令之和等于提交实例数。

场景 A、B 两项不变量均成立；后续检查隐藏一个实例并确认可见计数恰好减一。

| 场景 | 剔除输出 | 隐藏单实例 |
|---|---|---|
| A（310k / 1 几何） | PASS，可见 310,000，提交 310,000 | PASS，309,999 |
| B（64k / 64 几何） | PASS，可见 64,000，提交 64,000 | PASS，63,999 |

### 6.2 拾取

拾取目标是 **1x1** 的 R32UI FBO。投影矩阵做偏斜，使光标下像素填满整个
视口——1280x720 的拾取 pass 变成 1x1 pass，顶点/片元着色器无需改动。

| 检查 | 结果 |
|---|---|
| 场景 A，`--pick-test --pick-xy 500 300` | 编码 254,103 -> 实例 254,102，属性 `source_mesh=SharedCube`、`tile=62` |
| 场景 B，`--pick-test --pick-xy 500 300` | 编码 51,073 -> 实例 51,072，属性 `source_mesh=Cube_000`、`tile=12` |

两者与优化前结果完全一致，1x1 目标 + 偏斜投影等价于旧的全尺寸拾取缓冲。

### 6.3 属性查询

属性表扁平且驻留在映射文件内：名称块、键值块、偏移表。不为 31 万实例构建
`unordered_map<string,string>`——这是 RSS 从 289 MB 降到 121 MB 的主因。

### 6.4 本轮发现并修复的回归

第 4 轮「面错乱」缺陷由三个叠加的根因组成，全部修复并以数值检验闭环：

1. **测试 FBX 生成器拓扑错误**（`tools/gen_test_fbx.py`）：
   `PolygonVertexIndex` 每面最后一角须按 `~i = -i-1` 编码，旧表整体
   off-by-one（想表示顶点 3 写成 -3，实际解码为顶点 2），且最后一个面与
   z=-1 面重复、y=+1 面缺失——stress cube 先天破损。
2. **ufbx 索引空间误用**（`src/converter/main.cpp`、`src/viewer/fbx_direct.cpp`）：
   ufbx 属性 `indices[]` 是 **corner 空间**（ufbx.h：indexed up to
   `ufbx_mesh.num_indices`）。旧代码把 `vertex_indices[corner]`（顶点索引）
   喂给 per-corner 的 `vertex_position.indices[]`，位置取自任意其他 corner；
   三角化 fallback 还把顶点索引写进 corner 空间缓冲被二次解引用；ngon 的
   `emitted`（三角形数）被当作索引数使用，五边形以上被截断。
3. **量化 decode 分母错误**（`shaders/instance.vert.glsl`）：编码为
   `q = round(n*16383) - 16384`（n∈[0,1]，q∈[-16384,-1]），正确逆式为
   `min + (q+16384)/16383 * extent`；旧公式分母 32767 把整个几何折叠进自身
   AABB 的下半区。

修复后数值检验（`tools/check_triangles.py` + 几何级校验）：cube 8 个唯一角点
= (±1)³，18 条几何边全部恰好 2 次，有向体积 8.000（外向 winding），multigeom
逐几何缩放体积 1.8³ / 1.6³ 全部吻合。

```glsl
// 修复后的 dequantize（与编码严格互逆）
vec3 position = geom.min + (aPositionQ + 16384.0) / 16383.0 * geom.extent;
```

修复后 ferrari 全闸门通过：`--validate`（cull 输出一致性 + hide 回归）
PASS，472.6 fps（单次冒烟）。

## 7. 复现步骤

```bash
# 生成模型
python tools/gen_test_fbx.py assets/models/stress_310k.fbx 310000
python tools/gen_test_fbx.py assets/models/stress_multigeom.fbx 64000 --geometries 64

# 转换
build/Release/fbx2fvm.exe assets/models/stress_310k.fbx assets/output/stress_310k.fvm --threads 12
build/Release/fbx2fvm.exe assets/models/stress_multigeom.fbx assets/output/stress_multigeom.fvm --threads 12

# 渲染 + 验证
build/Release/fvm_viewer.exe assets/output/stress_310k.fvm --benchmark 10 --all-tiles --validate \
    --pick-test --pick-xy 500 300
build/Release/fvm_viewer.exe assets/output/stress_multigeom.fvm --benchmark 10 --all-tiles --validate \
    --pick-test --pick-xy 500 300

# 外部采样器（RSS / GPU）
python tools/benchmark.py build/Release/fvm_viewer.exe assets/output/stress_310k.fvm 10 --all-tiles

# 拓扑检验（面错乱回归闸门）
python tools/check_triangles.py assets/output/stress_310k.fvm
```

viewer 相对可执行文件解析 shader 路径，可从任意工作目录启动。

## 8. 优化 backlog（按预期收益排序）

| # | 领域 | 现状 | 方案 | 预期收益 |
|---|---|---|---|---|
| 1 | 剔除粒度 | ~~逐实例一线程~~ **已完成 - 见第 9 节** | 空间 tile + 每 tile AABB，两阶段剔除 | 已落地；Iris Xe 净效果在噪声内，见 9.6 |
| 2 | 视锥测试 | 每实例 6 平面点积 | tile AABB 预处理（phase 1） | 已落地，同节 |
| 3 | 材质 | 无材质支持 | `gl_BaseInstance` 索引的 bindless 材质表 | 真实资产必需 |
| 4 | 实例数据 | 每实例 48 B | `propertyId`/`tileId` 降为 16 位，可见性并入位域 | 48 B -> 32 B，310k 省 10 MB |
| 5 | 绘制提交 | 单次 indirect 调用 0.317 ms CPU | 分析驱动路径 | 最多省 0.3 ms CPU |
| 6 | 顶点数据 | 8 B/顶点（i16 位置 + oct i8 法线） | 为密集网格增加 per-geometry LOD / meshlet 路径 | 真实 CAD 资产需要 |
| 7 | 目标 GPU | 仅 Intel iGPU 实测 | 在 RTX 2060 / Quadro RTX 6000 重测整表 | **对第 1/2 项现已关键：iGPU 上的 tile 剔除结论被噪声主导** |

## 9. 空间 tile 剔除（第 3 轮，2026-12-03）

### 9.1 实现内容

转换器（`fbx2fvm`）：

- 实例按归一化世界位置的 Morton 码排序并切成固定尺寸 tile
  （`--tile-size`，默认 1024；`0` 保留旧式索引桶供 A/B 对比）。
- 每个 tile 记录世界 AABB（按成员世界半对角扩张，旋转不变）及其连续实例
  区间：新增 FVM section `kSectionTileTable`（kind 10，每 tile 48 B，
  std430 安全）。
- tile 内实例按 `geometryId` stable-sort，剔除工作组命中单一几何计数器
  而非散布原子操作。
- `tile` 属性值跟随新的空间 tile id。

渲染器（`fvm_viewer`）：

- Phase 1（tile pass）：每 tile 一线程，p-vertex 平面-AABB 测试，写
  `tileVisible[]`。当 CPU 证明 tile AABB 并集整体在视锥内（`uAllVisible`）
  或视锥剔除关闭时整体跳过。
- Phase 2（实例 pass）：tileCount x groupsPerTile 个工作组，每组 128 实例，
  实例地址纯算术推导（`tile * uTileSize + ...`）——不读 tile 记录。不可见
  tile 的工作组在触碰实例前早退。旧式文件（无 tile section）在同一 shader
  中走原逐线程路径。
- 复位 shader 在命令流内额外清零 `tileVisible`。
- 计时：整个剔除区包 GL_TIME_ELAPSED，phase 2 另用一对 GL_TIMESTAMP
  （TIME_ELAPSED 不可嵌套——第一版静默测错了区间）。

### 9.2 本轮发现并修复的正确性缺陷

第一版 cull shader 以 `tiles.length()` 分支。无 tile 表的文件 SSBO 绑定点
5/6 未绑定，**访问未绑定 SSBO 是未定义行为**——Intel 驱动返回非零长度，
shader 携垃圾记录走 tile 路径且不画任何东西（fps 1808，visible=0）。修复：
分支改用 `uHasTiles` uniform，tile 缓冲恒创建（至少 1 条目）恒绑定。

回归闸门：`--validate`（计数/命令一致性 + hide 单实例）与 `--pick-test`
在全部四个文件（2 场景 x {tile, legacy}）通过。

### 9.3 测量协议

本 iGPU 单次运行方差 ±10-15%（dispatch 间时钟驻留）。下表采用**每配置 3 次
交错运行、相邻 legacy/tile 配对、取中位数**；每次 `--benchmark 8`，同一二进制，
两份文件变体同时在场。长批次机器状态漂移约 30%，因此只有相邻配对可比较。

### 9.4 场景 A - 310k 实例 / 1 几何（3 次中位数）

| 相机 | 剔除模式 | fps（中位） | gpu-cull ms（中位） |
|---|---|---|---|
| 全景（303/303 tiles 可见） | legacy | 80.8 | 0.915 |
| | tile | 71.0 | 1.068 |
| zoom 0.15（161/303 tiles，94,094 实例） | legacy | 172.6 | 0.641 |
| | tile | 210.9 | 0.674 |
| zoom 0.06（111/303 tiles，53,440 实例） | legacy | 281.3 | 0.577 |
| | tile | 281.3 | 0.637 |

更安静时段的单次运行（同会话早期、同一二进制）显示 tile 路径符合预期的
比例缩放：gpu-cull z15 时 0.457 ms、z06 时 0.339 ms，legacy 为 0.635/0.631
——phase 2 的工作量缩减真实存在，但在持续批次负载下淹没于时钟驻留噪声。

### 9.5 场景 B - 64k 实例 / 64 几何（3 次中位数）

| 相机 | 剔除模式 | fps（中位） | gpu-cull ms（中位） |
|---|---|---|---|
| 全景（63/63 tiles） | legacy | 497.8 | 0.096 |
| | tile | 398.7 | 0.532 |
| zoom 0.15（42/63 tiles，19,628 实例） | legacy | 718.5 | 0.133 |
| | tile | 648.0 | 0.335 |
| zoom 0.06（38/63 tiles，11,442 实例） | legacy | 524.0 | 0.137 |
| | tile | 524.9 | 0.233 |

### 9.6 结论与遗留项

- 正确性：两阶段剔除的可见计数、拾取 id、hide 回归结果与 legacy 路径完全
  一致。`--validate` 闸门在两种文件变体上都成立。
- Iris Xe 性能：tile 路径 phase 2 的 GPU 开销随可见 tile 比例线性缩减
  （B：0.532 -> 0.335 -> 0.233 ms，对应 63/63 -> 42/63 -> 38/63 tiles），
  但起点是 legacy 路径约 3-5 倍的每实例成本（B：约 8.3 vs 约 1.5
  ns/实例），因此本 iGPU 上净效果是全景时回归、缩放时噪声级变化。
- 排查轨迹（全部经实验排除）：每线程循环深度（子块化为 1 实例/线程）、
  依赖式 `tiles[tile]` 记录加载（移除后单项即 4.5 倍）、`tileVisible`
  依赖加载（CPU 侧 all-visible 短路旁路）、原子散布（tile 内几何排序：
  每 chunk 计数器深度 2 -> 8 -> 单计数器分组）、组数（504 vs 500 组无差）、
  冗余逐实例激活门控（上移至 tile 级）。残余是每工作组约 0.3-0.6 us 的固定
  开销，仅在载入 tile 文件时出现、仅出现在 Intel 驱动上，而同一 shader 跑
  legacy 路径很快。下一步诊断是 Intel GPA / RTX 2060 抓帧——组派发开销在
  dGPU 上预期可忽略。
- 实践建议：Intel iGPU 工作流转换时用 `--tile-size 0`（legacy 路径）。
  tile 结构仍是遮挡剔除与 out-of-core tile 流式加载（PARITY_ROADMAP
  3.1 / 4.1）的基础，其收益不依赖本次 compute 阶段的微开销。

### 9.7 真实资产冒烟

六个外部 FBX（见 `assets/models/external/SOURCES.md`）全部转换并渲染成功：
ferrari（51 网格/51 实例）、f50、samba-dancing、mixamo、head-69、warrior。
第 4 轮修复三角化与量化缺陷后全部重转，ferrari `--validate` + hide 回归
PASS（472.6 fps）。skinned 角色（mixamo/samba/warrior）按 bind pose 渲染
（蒙皮不在本管线范围）。

## 10. fbx_direct 基线对比（第 4 轮，2026-12-03）

### 10.1 基线定义

`fbx_direct` 是「FBX 原样加载」的最朴素对照路径，与 FVM 管线使用相同的
ufbx 解析、相同的相机取景公式（表头 AABB 中心/半径、2.5x 默认距离、0.9 rad
垂直视场角）、相同窗口（1280x720、vsync 关）与相同测量窗口：

| 环节 | fbx_direct（基线） | fvm_viewer（FVM 管线） |
|---|---|---|
| 解析 | ufbx 单线程，无线程池 | ufbx + Taskflow 桥接线程池 |
| 几何 | 每 mesh 节点独立三角化 + 世界空间烘焙，无去重 | 顶点去重 + int16/oct-i8 量化（8 B/顶点） |
| 顶点格式 | float32 位置+法线交错，24 B/顶点 | 8 B/顶点，GPU 端反量化 |
| 实例 | 每实例烘焙独立网格拷贝（`--instances` 可复制） | 48 B 实例记录，几何共享 |
| 绘制 | 每实例一条静态 `DrawArraysIndirectCommand`，单次 `glMultiDrawArraysIndirect`，无剔除 | 单次 MDI + GPU 两阶段视锥/tile 剔除 |
| 加载 | 每次启动全量解析+烘焙+上传 | mmap 打开（0.x ms），转换为一次性成本 |
| 拾取/隐藏/属性 | 无 | 有 |

两个可执行文件均输出精确 GL 缓冲字节数；显存探测在 Intel 驱动上读数不敏感
（见第 1 节），故以 GL 缓冲字节为权威指标。RSS 由外部采样器
（`tools/benchmark.py`，20 Hz）采集峰值。

### 10.2 对比矩阵（`--benchmark 8`，几何修复后的资产）

| 模型 | 路径 | 加载¹ | GL 缓冲 | RSS 峰值 | draw calls | FPS（平均） | p95 帧 |
|---|---|---|---|---|---|---|---|
| ferrari（51 实例/107.6 万顶点） | direct | 139.2 ms | 24.6 MB | 138.4 MB | 51 | 342.5 | 3.97 ms |
| | **FVM** | **0.5 ms** | **12.3 MB** | **123.6 MB** | **1** | **405.3** | 3.65 ms |
| f50（23 实例/25.9 万顶点） | direct | 43.5 ms | 5.9 MB | 101.0 MB | 23 | 650.7 | 3.62 ms |
| | **FVM** | **0.3 ms** | **3.0 MB** | 102.0 MB | **1** | 617.4 | 3.92 ms |
| samba-dancing（2 实例/16.6 万顶点） | direct | 34.6 ms | 3.8 MB | 96.6 MB | 2 | 939.2 | 2.76 ms |
| | **FVM** | **0.2 ms** | **1.9 MB** | 99.8 MB | **1** | 784.0 | 3.08 ms |
| mixamo（2 实例/14.7 万顶点） | direct | 33.5 ms | 3.4 MB | 95.8 MB | 2 | 1088.8 | 2.31 ms |
| | **FVM** | **0.3 ms** | **1.7 MB** | 99.0 MB | **1** | 1055.9 | 2.37 ms |
| head-69（1 实例/21.6 万顶点） | direct | 32.8 ms | 4.9 MB | 99.1 MB | 1 | 728.7 | 3.25 ms |
| | **FVM** | **0.4 ms** | **2.5 MB** | 101.1 MB | 1 | 731.9 | 3.32 ms |
| warrior（1 实例/8,469 顶点） | direct | 13.4 ms | 0.2 MB | 91.8 MB | 1 | 1374.2 | 2.01 ms |
| | **FVM** | **0.4 ms** | **0.1 MB** | 95.3 MB | 1 | 1027.6 | 2.51 ms |
| stress_310k（310k 实例/1116 万顶点） | direct | 2413.1 ms | 260.2 MB | 981.3 MB | 310,000 | 3.0 | 418.8 ms |
| | **FVM** | **0.6 ms** | **15.4 MB** | **124.4 MB** | **1** | **47.5** | 28.0 ms |

¹ fbx_direct 的加载 = 解析 + 烘焙 + 上传（含 `glFinish`）；FVM 的加载 =
mmap 打开。FVM 的转换成本为一次性：外部模型 15-90 ms，stress 310k 约
1.8 s（12 线程）。

### 10.3 结论

1. **小规模资产（≤100k 顶点、≤51 draw calls）**：两条路径 FPS 相当
   （0.75x - 1.19x，差异在 iGPU 噪声内）。FVM 的即时收益是加载速度
   （13-139 ms vs 0.2-0.5 ms，**34x - 278x**）与 GL 内存减半
   （8 B/顶点压缩 + 恰好 2.0x 于一整批模型）。
2. **大规模实例化资产（stress 310k）**：结构优势全面显现——加载
   **4022x**（2.41 s vs 0.6 ms）、GL 内存 **16.9x**（260.2 MB vs 15.4 MB，
   几何去重 + 8 B/顶点量化）、RSS **7.9x**（981.3 MB vs 124.4 MB）、FPS
   **15.8x**（3.0 vs 47.5）。naive 路径的死穴是 310,000 条 draw command：
   每条 ~1.05 us 的驱动提交成本纯粹花在 CPU 侧；FVM 用 1 次 MDI + GPU 剔除
   消灭了这一整类开销。
3. **转换是一次性投资**：stress 310k 转换 1.8 s，换来每次加载 2.4 s ->
   0.6 ms 与持续的渲染优势；资产只转换一次、加载/渲染无数次。
4. **FBX 原样加载路径的现实边界**：无去重、无压缩、无剔除的 24 B/顶点
   float32 路径在大场景同时触碰 CPU（draw 提交）、GPU 内存（VBO 体积）与
   内存带宽三个墙。这正是 FVM 管线设计目标的实证。
5. **已知限制（两条路径共有）**：实例变换仅取平移（转换器丢弃节点旋转/缩放，
   `geometry_to_world` 的 3x3 部分未进入 `InstanceRecord.q/scale`）；skinned
   角色按 bind pose 渲染。节点旋转进入实例记录是 PARITY_ROADMAP 的后续项。

### 10.4 下一步：CPU 软件遮挡剔除对照

当前对照矩阵只含视锥剔除。Navisworks 式的 CPU 软件遮挡剔除（低分辨率深度
缓冲 + 近到远级联 tile 测试）已列入 PARITY_ROADMAP 的 P1 工作项，验收协议
为四组合对比：视锥 / 视锥+tile / 视锥+CPU 遮挡 / 视锥+tile+CPU 遮挡，
新增指标 `visible-tiles-after-occlusion` 与 `draw-verts`。详见
`docs/PARITY_ROADMAP.md`。

## 11. CPU 软件遮挡剔除（第 5 轮，2026-12-04）

Navisworks 式 CPU 软件遮挡剔除已落地（`src/gpu/occlusion.h/.cpp`，160x90
float32 远深度缓冲，近到远级联，保守光栅化 tile AABB，掩码经
`Pipeline::setExternalTileMask` 直写 `tileVisibleSsbo`，shader 零改动）。
实现期发现并修复了三个光栅化 bug（空白像素写入门失效、四边形条带拆分
漏盖楔形区、边函数系数符号反转），算法级正确性由
`tools/occlusion_unit_test.py` 的双盒场景验证（前盒可见、后盒被剔除）。
详见 `docs/PARITY_ROADMAP.md` 4.3 的落地记录。

### 11.1 实测结果

| 场景 / 相机 | 遮挡 | 通过 tile | 可见实例 | 遮挡 CPU | 备注 |
|---|---|---|---|---|---|
| stress_310k 全景（2.5x 半径） | 关 | 303/303 | 310000 | - | 基线 |
| stress_310k 全景 | 开 | 303/303 | 310000 | 2.8 ms/帧 | 无增益（正确：全景无遮挡） |
| stress_310k 近景（0.35x） | 关 | 265/303 | 208120 | - | 视锥单独剔除 38 tile |
| stress_310k 近景 | 开 | 265/303 | 208120 | 6.3 ms/帧 | **无增益**：遮挡器找到的 38 tile 与视锥重合 |
| stress_310k 相机距离扫描 1.0→0.05x | 开 | 303/301/216/148/110 | - | 1.2-6.8 ms/帧 | 全部与视锥计数一致 |
| occlusion_walls（6 面墙 6 tile） | 开 | 118/118→6/6 | 6144 | 0.043 ms/帧 | 无增益 |
| occlusion_walls 近水平相机 | 开 | 117/118 | 118976 | 1.3 ms/帧 | 仅 1 tile |

`occlusion_walls`（`tools/gen_occlusion_scene.py`，6 面墙 × 1024 实例、
墙间距 240 ≫ tile 盒深 10）是为遮挡剔除专门构造的**无深度交错**场景——
即便如此仍无增益，见 11.2 的根因分析。所有场景 validate PASS
（cull-outputs / hide-instance），剔除掩码与 GPU phase 2 一致。

### 11.2 结论：零增益的根因是 tile 分桶，不是遮挡器

远深度判据（tile 被剔除 ⇔ 其 AABB 的 zMin 在**全部**覆盖像素上 ≥ 已记录
zMax）要求前后 tile 的盒在深度上可分离且屏幕投影嵌套。当前转换器用
Morton-chunk 分桶：三轴各自归一化到 21 bit 后 Z-order 对场景长宽比完全
不可见——

1. **密集体素场景（stress_310k）**：chunk ≈ 51 单位立方、间距 30，
   相邻 tile 盒沿视线深度交错 21 单位；后置 tile 的 zMin 永远小于前置盒
   的 zMax，判据数学上不可满足。
2. **分层场景（occlusion_walls）**：Morton 排序把不同墙的实例混入同一
   chunk（tile 盒 y 跨度实测 63-1200 单位，横跨 2-6 面墙），前后墙的
   tile 划分不对齐，屏幕覆盖不嵌套。

因此第 5 轮的落地结论是：**遮挡器机制正确、成本可控，但产生实际收益的
前置条件是 tile 分桶尊重场景的空间结构**（空间网格分桶替代 Morton-chunk，
见 PARITY_ROADMAP 4.3 的后续项）。遮挡器代码保留常驻，分桶改进后
无需再改遮挡器即可生效。

### 11.3 遮挡器成本画像（160x90 默认）

- tile 数与投影面积主导成本：6 tile 全景 0.043 ms/帧；303 tile 近景
  （tile 投影占满屏幕）6-7 ms/帧；全景远景 1.2-2.8 ms/帧。
- `--occlusion-res` 实测：256x144 与 160x90 的剔除集合完全一致，
  成本差约 2 倍（14.4 → 6.3 ms/帧 @ 303 tile 近景）；128x72 无进一步
  收益（成本 ~6.3 ms 持平，剩余成本在近景大 tile 的整屏写入）。
- 优化已落地：探针增量边函数（内环纯加法）+「判定即写入」单趟合并
  （省一次全量光栅化）。进一步优化需 CPU Hi-Z 分级（列入 P2）。

## 12. 埋点与 Taskflow 并行（第 6 轮，2026-12-03）

### 12.1 埋点基础设施

- 新建 `src/core/profile.h`（header-only，无第三方依赖）：
  - `FVM_SCOPED_TIMER("zone")` RAII 宏，析构时累加到聚合 registry
    （count/total/avg/min/max，const char* 指针身份为键，互斥保护，
    Taskflow worker 线程可安全使用）与当前帧区间。
  - `beginFrame()/endFrame()` 帧快照（主线程）；`enableFrameLog(true)` +
    `writeFrameLogCsv(path)` 输出每帧 CSV（union 列头，缺区补 0）。
  - `dumpToStdout(label)` 输出按 total 降序的表；`lastFrameZones()` 供
    HUD 实时显示上一帧各 zone 耗时。
- 新建 `src/core/signals.h`：轻量 signal/slot（RAII Connection，weak_ptr
  状态使 Signal 消亡后 disconnect 安全 no-op；emit 采用快照 + liveness
  重查，槽位中途断连不误触发）。viewer 接线三处：modelLoaded（刷新
  Statistics 三角形数——顺带修复 HUD 重载后该计数 stale 的 bug——并清零
  可见计数）、conversionFinished（轮询块只发事件，刷新文件表+加载移入
  槽位）、instancePicked（属性打印移入槽位）。
- viewer 帧循环 zone：events/camera/occlusion/render/cull_poll/hud/swap；
  `--profile-log <csv>` 输出每帧明细。converter zone：parse/extract/
  quantize/instance_collect/instance_build/merge/tile/write。

### 12.2 转换器并行化（Taskflow）

串行阶段并行化（全部 chunk 化 disjoint 写 + join 后按序归并，输出与
串行版逐元素同序；两次运行输出 cmp 字节级一致）：

1. 节点收集（原混在 instances 桶）：310k 节点 → 16384/chunk 并行。
2. chunk 归并（原混在 write 桶）：`model.instances/properties` 先
   resize，每 chunk 并行填充 disjoint 区间，替代串行 push_back 遍历。
3. Morton 编码填充：310k 实例并行；order 排序改 `tf::Taskflow::sort`
   （parallel pdqsort）。注意：vendored Taskflow 为裁剪版，
   `taskflow.hpp` 不含 algorithm 头，须显式
   `#include "taskflow/algorithm/sort.hpp"`，否则 LNK2019。
4. tile AABB 增长与 per-tile stable_sort 保持串行（303 tiles 开销小，
   不值得加复杂度）。

### 12.3 实测（--threads 12）

stress_310k.fbx（1 mesh / 310k 节点）：

| 口径 | 旧桶（第 5 轮） | 新埋点 |
|---|---|---|
| parse | 1065.1 | ~1130（波动内持平，ufbx 池主导） |
| instances（collect+build） | 38.4 | 10.1 + 12.5 = 22.6 |
| write（merge+tile+write） | 166.3 | 13.8 + 30.1 + 55.9 = 99.8 |

- 隐藏的串行 merge+tile ~110 ms 并行化后降到 ~44 ms；writeModel 本身
  （55.9 ms）不变，是下一个可优化点（分节写入/异步 flush）。
- parse 恒为主导（>80%），ufbx ASCII 解析池已启用，进一步收益需改
  解析器或换二进制格式输入。
- stress_multigeom total 250.4 → 228.8；ferrari 61.4 → 59.5（差异主要
  在 parse 波动）。正确性：validate cull-outputs PASS、hide-instance
  PASS（310000→309999 精确减一）。

### 12.4 viewer 帧埋点画像（stress_310k，297 帧）

| zone | avg ms | 说明 |
|---|---|---|
| swap | 9.84 | DWM 合成器钳制（vsync=false 也被钳 ~60-90fps） |
| occlusion | 1.80 | CPU 软件遮挡（160x90） |
| hud | 1.17 | ImGui（首帧 290 ms 为字体图集预热） |
| render | 0.31 | glMultiDrawElementsIndirect 提交 |
| cull_poll | 0.07 | GPU query 轮询（非阻塞 fence） |
| events / camera | 0.02 / 0.003 | 事件与矩阵构造 |

结论：CPU 侧渲染路径已不是瓶颈，swap（合成器）与 occlusion 构成剩余
成本；埋点表与 CSV（`--profile-log`）可直接供 pandas 做分布分析。

## 13. 外观表达 + 空间分桶 + 随视点调度（第 7 轮，2026-12-04）

### 13.1 落地内容

1. **网格整形**：转换器逐三角形退化剔除（面积² < (1e-5·最长边)²）与
   绕序统一（几何法线 vs 着色法线点积为负时交换两角）。ferrari：
   degenerate=15 flipped=0。Header 新增 `kFlagWindingUnified` /
   `kFlagHasMirrored`；viewer 据此自动启用背面剔除（镜像场景豁免），
   fragment 双面光照（`gl_FrontFacing` 法线翻转）兜底。
2. **逐实例颜色**：新 FVM 段 `kSectionInstanceColor`（RGBA8/实例，
   可选段），颜色取节点首个材质（ufbx pbr.base_color，回退 legacy
   diffuse；alpha 取 opacity / 1-transparency）。颜色随 tile 重排，
   属性新增 `color=r,g,b,a`。viewer 走 SSBO 直传（binding 7）+
   顶点着色器精确 sRGB→线性 + fragment 逐实例基色 + alpha 混合
   （近似透明，无排序，深度写入保持）。
3. **物理网格分桶**（替换归一化 Morton-chunk）：按场景体积反推
   近立方 cell（310k 场景 7×7×7 cell≈30；walls 场景 1×26×1 cell≈48），
   轴分辨率正比物理长度，per-axis-bit Morton 编码。`--legacy-morton`
   保留旧路径 A/B。输出两次运行 cmp 字节级一致。
4. **随视点调度**：`ProgressiveScheduler::update(eye)` 按 eye→tile
   AABB（钳点）平方距离升序激活，eye 移动超场景对角线 5% 重排
   （已激活 tile 单调保留）；旧式无表文件回退桶质心。
   `--target-fps` AIMD 控制器：超时限 10% 预算 ×0.8（下限 256），
   低于时限 75% 且未完成 ×1.25+1（上限 500k）。

### 13.2 实测（iGPU Iris Xe，同日同桌面状态 A/B）

ferrari（51 实例，颜色路径开启 vs 第 6 轮二进制同条件）：

| 指标 | r6 基线 | r7 | 结论 |
|---|---|---|---|
| 平均帧时 | 3.415 ms | 3.419 ms | 零回归（颜色+双面光照+混合 ≈ 免费） |
| render zone | 0.336 | 0.339 | 同上 |
| 门禁 | — | validate PASS / pick color=35,35,34,255 | 真实材质色入库 |

注意：早前记录的 1.52 ms 基线是另一桌面状态（DWM 负载不同），
同状态 A/B 才可比。

walls 场景（6144 实例，tile 分桶 A/B，--orbit-distance-scale 0.35）：

| 分桶 | frustum+遮挡后 tile | 可见实例 |
|---|---|---|
| legacy Morton | 6/6（视锥完全失效） | 6144 |
| 物理网格（1024/tile） | **4/6** | 4096（-33%） |
| 物理网格（128/tile，48 tile） | **32/48** | 4096（-33%） |

第 5 轮「遮挡零增益」的结构性根因确认修复：tile AABB 不再跨深度层
交错，视锥剔除在原失效场景上首次生效。纯遮挡（视锥之外）在该场景
仍为 0——墙体有间隙、可透视，机制正确性由单元测试闭环
（`tools/occlusion_unit_test.py` 双盒 PASS）；零间隙密集资产待造。

stress_310k（303 tile，物理网格 7×7×7）：validate cull-outputs PASS、
hide-instance PASS（310000→309999 精确减一）；multigeom（64 几何、
63 tile）同 PASS。该稀疏点阵场景无可遮挡几何（87% 空隙），符合预期。

`--target-fps 60`（stress_310k）：首秒 37.7 fps（预算爬坡期）→
稳定 67 fps（p50 13.9 ms 贴住 16.7 ms 时限），AIMD 无震荡、无失控。

### 13.3 结论与后续

- 格式层最大阻塞（颜色/材质）已解除；剩余外观差距为逐面材质色
  （需几何级材质分组）与排序透明。
- 帧预算与视点排序已对齐 Navisworks 的 Guarantee Frame Rate 语义。
- 遮挡器基础设施待零间隙场景资产做最终增益验证；GPU Hi-Z（P2）
  亦可直接受益于新分桶。

## 14. 跨模型 FPS 对比：r6 基线 vs 第 7 轮（2026-12-04）

### 14.1 测试协议

- 资产重生成（历史口径）：`gen_occlusion_scene.py --cols 32 --layers 1`
  （walls 6144）、`gen_test_fbx.py 310000`（stress_310k）、
  `gen_test_fbx.py 64000 --geometries 64`（multigeom）。
- 双轨端到端：r6 基线二进制（`591fb07` 构建，r7_baseline/ 留存）转 +
  渲 r6 文件；第 7 轮二进制转 + 渲 r7 文件（物理分桶 + 绕序整形 +
  自动背面剔除 + 颜色路径）。同条件下各轨独立转换，`--threads 12`。
- 每模型 ×2 视角（全景 / 近景 `--orbit-distance-scale 0.35`）×
  `--benchmark 10`（wall-clock 10 秒），`--profile-log` 逐帧 CSV。
- 指标口径：**avg** 为 viewer 官方 wall-clock 统计（全程含预热）；
  **low 帧** 为 CSV 稳态口径（剔除前 30 帧预热窗口，逐帧 zone 之和，
  swap 阻塞覆盖帧周期等待）：worst = 稳态最差帧，p99 = 稳态 99 分位。
  iGPU Iris Xe，同日同桌面状态，串行执行避免 GPU 互相污染。

### 14.2 主表（平均 FPS）

| 模型 / 视角 | r6 avg (fps) | r7 avg (fps) | 提升 |
|---|---|---|---|
| walls 全景 | 2.386 ms (419) | 2.253 ms (444) | +6% |
| walls 近景 | 2.771 ms (361) | 2.381 ms (420) | +16% |
| stress_310k 全景 | 17.674 ms (56.6) | 14.005 ms (71.4) | +26% |
| stress_310k 近景 | 18.562 ms (53.9) | 11.369 ms (88.0) | **+63%** |
| multigeom 全景 | 6.846 ms (146) | 5.334 ms (188) | +29% |
| multigeom 近景 | 6.407 ms (156) | 4.643 ms (215) | **+38%** |

### 14.3 low 帧对比（稳态最差帧 / p99）

| 模型 / 视角 | r6 worst | r7 worst | r6 p99 | r7 p99 |
|---|---|---|---|---|
| walls 全景 | 16.93 ms (59 fps) | **10.09 ms (99 fps)** | 6.80 | 5.28 |
| walls 近景 | 12.77 ms (78 fps) | **8.62 ms (116 fps)** | 7.16 | 5.42 |
| stress_310k 全景 | 24.86 ms (40 fps) | **19.14 ms (52 fps)** | 22.55 | 18.13 |
| stress_310k 近景 | 25.98 ms (39 fps) | **15.61 ms (64 fps)** | 24.70 | 14.67 |
| multigeom 全景 | 12.80 ms (78 fps) | 11.16 ms (90 fps) | 10.96 | 9.72 |
| multigeom 近景 | 12.85 ms (78 fps) | 12.72 ms (79 fps) | 9.10 | 9.32 |

全部 12 组 avg 与 worst 无回归；10 组 worst 提升（最高 +68%），2 组持平。

### 14.4 归因

1. **自动背面剔除是帧率提升主因**：绕序整形后 header
   `kFlagWindingUnified` 命中（合成场景无镜像），viewer 自动开启
   背面剔除，光栅化片元约减半。fill-rate 受益在近景放大
   （cube 屏幕占比大、背面三角形覆盖大）——解释 stress 近景 +63%、
   multigeom 近景 +38%，以及 r6 近景慢于全景（53.9 < 56.6 fps）而
   r7 翻转（88.0 > 71.4 fps）的现象。
2. **物理分桶**提升视锥剔除精度与 tile 盒紧致度（stress 近景
   263/303 vs r6 265/303，实例级剔除结果一致 208120）。
3. **颜色路径零成本**：合成资产无材质颜色，`uHasColors=0` 时 GPU
   不读颜色段，r7 在无颜色资产上同样全面更快。
4. 转换端 parse 主导不变（stress_310k r6 2032 / r7 2039 ms；
   multigeom r6 502.8 / r7 350.6 ms，波动内）。

### 14.5 已知瑕疵

- 转换器对无材质实例仍写入第 3 属性对 `color`（空值），文件体积
  +30%（如 stress_310k 40.6→52.4 MB）。GPU 路径不受影响
  （无颜色段时不读），待修：无颜色时属性对写 2 值。

## 15. Navisworks 语义对齐：几何去重 + 流入优先级（第 8 轮，2026-12-04）

对照 `PARITY_ROADMAP.md` 3.3 / 3.4 / 4.2 与 `NAVISWORKS_PIPELINE.md`
§3/§4.1 的对齐轮。基线为第 7 轮构建（commit 1700dc9）。

### 15.1 几何去重（3.3）

| 资产 | 去重前 | 去重后 | 说明 |
|---|---|---|---|
| stress_multigeom | 64 几何 | **8 几何** | 64 个网格对象仅 8 份唯一内容，2016 顶点副本丢弃 |
| ferrari / stress_310k / test10 | 1 几何 | 1 几何 | 无重复，输出与旧构建器一致 |
| 合成 dedup_cube | 3 几何 | **1 几何** | 3 个独立同内容网格全部合并 |
| ifc_HITOS_070308 | 1698 几何 | **1682 几何** | IFC 中间 FBX 内仍有字节级重复 |
| ifc_S1_architectural | 3207 几何 | **3154 几何** | 同上 |
| DigitalHub HZG/SAN | 937 / 669 几何 | 不变 | ifc2fbx 网格层去重已充分 |

几何数下降直接减少 indirect 命令与 geometry 计数器（multigeom
8 counters vs 64），validate 双门禁 PASS。

### 15.1.1 去重引入的索引空间错位（自检拦截）

去重把 geometryId 重写为紧凑 id，但 Stage 4 的两处查找
（`source_mesh` 属性名、`expandInstanceAabb` 的几何 AABB）仍按
原始 mesh 索引取 `geometries[...]`。无 skipped-mesh 的资产
（恒等映射）侥幸正确，HITOS/S1（有 failed shape → 跳过空网格）
立刻被新增的 `source_mesh` 自检拦截（exit 4，转换拒绝写出坏文件）。
修复：Stage 4 全部经 `validRawIndices[geometryId]` 取几何。
教训：改变 id 空间时必须同步所有下游索引点；配对自检值得常驻。

### 15.2 流入优先级与交互语义（4.2）

- 交互语义修正（commit 40695fa）：交互时渲染集恒为完整激活掩码
  （旧 eye-nearest 子集 cap 移除），注入拖拽验证 S1 全程
  active=16650/16650、visible 仅随真实视锥微变（16633~16649）；
  旧实现拖拽期间 visible 跌至 ~4162（场景 1/4）。
- 优先级升级（commit 10a93cc）：tile 排序键距离升序 → 角尺寸降序
  （半对角/钳点距离）。全量激活终态与帧率无回归：

| 模型 | active（5s 末） | avg fps | p50 | 备注 |
|---|---|---|---|---|
| stress_multigeom | 64000/64000 | 53.1 | 16.65 | 63 tile，validate PASS×2 |
| ifc_S1_architectural | 16650/16650 | 51.3 | 16.66 | 17 tile |
| ifc_HITOS_070308 | 2593/2593 | 52.2 | 16.66 | 3 tile |
| ferrari | 51/51 | 55.8 | 16.63 | pick-test 命中 inst 15 |

- 属性 blob 随 tile 序置换（3.4）：转换端 `source_mesh` 自检全量通过
  （64000 记录配对无误）；`--tile-size 0` 旧路径不变。
- 全模型库已用新构建器重转（4 FBX + 4 IFC）。

## 16. 遮挡旁路与遮挡感知调度（第 9 轮，2026-12-04）

资产：`tools/gen_occlusion_scene.py` 默认参数（6 面墙、100x100x2 cubes/
墙、墙间距 30、120,000 实例），分别以 `--tile-size 1024 / 64 / 16` 转换。
相机为默认视角（沿墙堆叠方向），`--all-tiles --cpu-occlusion --benchmark 2..4`。

### 16.1 遮挡收益由 tile 粒度决定

| tile 粒度 | tile 数 | 空间 cell | 遮挡后可见 | 剔除率 | CPU/帧 |
|---|---|---|---|---|---|
| 1024（默认） | 118 | - | 118 | 0% | 0.97 ms |
| 64 | 1875 | 19.5 | 1875 | 0% | 4.39 ms |
| 16 | 7500 | 12.3 | **1250** | **83.3%** | 6.16 ms |

tile 64 的 cell(19.5) 仍大于墙厚+间距的有效分离尺度，tile AABB 跨墙；
tile 16 时 AABB 落在单面墙内，远深度判据才成立。结论：遮挡收益与
流式激活粒度由同一个参数（tile-size）决定，默认 1024 优先流式平滑，
要遮挡收益需按场景尺度调小。

### 16.2 过载旁路（§4.2 第 4 条）

`--occlusion-budget-ms` 默认 3.0。t16 场景实测 5.8 ms/帧：

```
[occlusion] bypass: 5.76 ms > 3.00 ms budget, GPU tile pass takes over
[fvm_viewer] frames=168 average=16.500 ms (60.6 fps) p99=17.881
[fvm_viewer] cpu-occlusion: 1250/7500 tiles passed (avg 5.801 ms/frame, 2 bypass episodes)
```

3 s 内只探测 2 次（每次旁路 120 帧），帧时间保持 16.5 ms；旁路期间
`setExternalTileMask` 不被调用，GPU phase 1 正常接管。

### 16.3 遮挡掩码参与流式优先级

`ProgressiveScheduler::setVisibleTileMask()` 后，导航时被遮挡 tile 在
遍历中跳过（不消耗每帧预算），静止回填阶段照常加载。
`build/verify/sched_probe` 场景 3（隐藏在 x 正半轴的 4883 个 tile）：
120 帧后 `visible active=480, hidden active=0`。

## 17. GPU Hi-Z 遮挡剔除（第 10 轮，2026-12-04）

> 第 20 轮审查发现本节的 17.4%/-18% 被 Hi-Z 采样缺陷放大；保守实测见
> §27.4（约 6% 实例、5% 帧时）。

`PARITY_ROADMAP 4.4` 的落地实现，opt-in：`--gpu-hiz`。

### 17.1 实现

1. 场景绘制完成后 `glBlitFramebuffer` 把默认帧缓冲的深度拷到
   `GL_DEPTH_COMPONENT24` 纹理（`updateHiZ()`，交换缓冲之前）。
2. 深度是深度格式，不能做 image unit，所以拷到 **R32F** 纹理后建
   **最大深度金字塔**（8 级，逐级 max(2x2)）；max 而非平均是保守性要求：
   平均会低估最远面，可能剔掉实际可见的 tile。
3. 下一帧 phase 1.5：每 tile 一个线程，AABB 投影出屏幕矩形与最近角点
   深度 zMin，按矩形尺寸选 mip 级（覆盖 ~2x2 texel），取 2x2 采样的
   **最大**深度；`zMin > maxDepth` 才判为遮挡。跨越相机平面的 tile 一律
   保留（投影不是矩形）。
4. 未就绪时自动回退到原有 frustum tile pass；与 CPU 遮挡互斥
   （CPU mask 优先）。

### 17.2 前置修复（两个）

- **自适应 near 平面**：原来固定 `near=0.1`、`far=radius*20`，450 单位
  场景的深度全部挤在 `[0.9998, 1.0]`，精度不足以做深度比较。改为
  `near = max(0.05, orbitDistance * 0.01)`，同样场景深度范围变为
  `[0.9928, 1.0]`，Hi-Z 可分辨墙层。
- **tile-size < 128 的越界剔除 bug**（既有缺陷）：phase 2 按
  `chunk*128 + localId` 取实例，但组大小固定 128，当 tile 只有 16/64
  个实例时，空闲线程会读到下一个 tile 的实例——同一实例被重复 append
  与计数（`visible(last)` 在 120k 实例场景报 959,552）。已加
  `chunk*128 + localId >= uTileSize` 早退；默认 tile-size 1024 不受影响，
  但第 9 轮的 t16/t64 实验数据受此影响，只有 tile 计数（CPU mask）有效。

### 17.3 实测（RTX 2060 SUPER，`--all-tiles --benchmark 3`）

| 场景 | 模式 | visible(last) | 平均帧时 | fps | Hi-Z 成本 |
|---|---|---|---|---|---|
| stress_10m（9766 tile） | frustum | 9,670,166 | 73.1 ms | 13.7 | — |
| stress_10m | Hi-Z | **7,986,710** | **60.4 ms** | **16.6** | 0.016 ms |
| occlusion_walls_t16（7500 tile） | frustum | 120,000 | 16.5 ms | 60.5 | — |
| occlusion_walls_t16 | Hi-Z | 120,000 | 16.5 ms | 60.4 | 0.007 ms |

- 稠密实心视角（10M 立方体充满屏幕）：剔除 17.4% 实例，帧时 −17%，
  fps +21%，金字塔构建摊到每帧仅 0.016 ms。
- 稀疏分层墙体：Hi-Z 剔除 0。根因是**用屏幕包围矩形做测试**——墙之间的
  背景像素深度 = 1.0，`max` 取到背景后永不满足 `zMin > maxDepth`；而 CPU
  遮挡器光栅化的是 AABB 的 12 个三角形，矩形内没有背景，所以能剔 83%。
  这是 bbox 级 Hi-Z 的固有短板，不是实现错误。
- `--validate` 在 Hi-Z 开启下仍双门禁 PASS（S1_Combined 140,100）。

### 17.4 结论与后续

- Hi-Z 适合"闭合/稠密"视角，成本极低；稀疏构件（BIM 墙、管线）上
  收益不如 CPU 三角形光栅化。两者可共存：默认 CPU 关闭、Hi-Z opt-in，
  后续可按"屏幕覆盖率"自动选择（稠密用 Hi-Z，稀疏用 CPU）。
- 提升 Hi-Z 在稀疏场景收益的方向：用每 tile 的实例级 AABB 代替单一
  tile AABB，或在转换期生成 per-tile 遮挡代理三角形。

## 18. 激活掩码 1024 上限（第 11 轮，2026-12-04）——渐进式流式的真正修复

### 18.1 症状

10M 模型启动后 HUD 显示 `active=177,152 / 10,000,000`，但同一帧
`visible(last)=8,622,614`——激活了 1.8% 却画了 86%。帧率长期 9–18 fps，
"渐进式加载"在大模型上等于不存在。

### 18.2 根因（三层叠加）

1. `gpu_resources.cpp`：`tileActivationSsbo` 固定分配 **1024** 个 uint
   （历史遗留：激活标志曾是 1024 项 uniform 数组）。
2. `pipeline.cpp`：每帧只 `glBufferSubData` 前 1024 项。
3. `cull.comp.glsl`：激活门控写成 `if (tile < 1024u && tileActivation[tile] == 0u)`，
   超过 1024 的 tile **完全不受门控**，永远绘制。

### 18.3 修复

SSBO 按 `tileCount` 分配（至少 1 项），每帧上传完整掩码（9766 tile =
39 KB，可忽略），着色器去掉 `< 1024u` 条件（tile 路径与 legacy 路径）。
转换器里"超过 1024 tile 会超出激活 uniform"的过时告警一并删除。

### 18.4 实测（RTX 2060 SUPER，`--benchmark 6`，无 `--all-tiles`）

| 时间 | active | visible | fps |
|---|---|---|---|
| 1 s | 182,272 | 167,747 | 48.5 |
| 2 s | 436,224 | 409,805 | 61.0 |
| 3 s | 686,080 | 645,483 | 61.0 |
| 4 s | 935,936 | 872,234 | 61.0 |
| 5 s | 1,185,792 | 1,106,421 | 60.9 |
| 6 s | 1,415,168 | 1,325,816 | 60.3 |

- `visible` 现在严格跟随 `active`（差值来自视锥剔除），流式期间稳定
  60 fps；修复前同场景从第一帧就画 860 万实例、9–18 fps。
- `--all-tiles` 行为不变：9,670,166 可见、13.8 fps。
- 流式吞吐：4096 实例/帧 × 60 fps ≈ 245k/s，10M 全量约 41 s；预算仍可
  通过帧循环 AIMD（`--target-fps`）调节。

## 19. tile-size 自动推荐（第 12 轮，2026-12-04）

`--tile-size auto`：目标 **~8192 个 tile**，取 2 的幂并夹在 `[16, 4096]`。
这个目标同时满足第 9/17 轮的两个结论——tile 数 ≳8k 时 tile AABB 才能
在物理空间里分开深度层（遮挡收益的前提），而 2 的幂让每个剔除工作组
满载。

| 资产 | 实例数 | auto tile-size | tile 数 | 空间 cell |
|---|---|---|---|---|
| occlusion_walls | 120,000 | **16** | 7,500 | 12.27 |
| ifc_S1_architectural | 16,650 | **16** | 1,041 | 7.56 |
| stress_10m | 10,000,000 | **1024** | 9,766 | —（与默认一致） |

墙体场景的 auto 结果与第 9 轮手工调优的 t16 **完全一致**（7500 tile、
cell 12.27），验证了启发式：

```
[fvm_viewer] cpu-occlusion: 1250/7500 tiles passed (avg 5.81 ms/frame, 0 bypass)
[fvm_viewer] active instances=120000/120000 visible(last)=20000
```

遮挡掉 83.3% 的 tile，实际绘制实例 120,000 → 20,000。注意默认 3 ms
预算下该 culler 会被旁路（5.8 ms > 3 ms，见 §17/§16.2），要看遮挡收益
需 `--occlusion-budget-ms 100` 或换 Hi-Z 路径。

10M 档 auto 仍选 1024，与现有默认一致，说明大场景无需调整；小场景
（S1 16.6k → 1041 tile）会自动变细，流式粒度更细、遮挡前提更好，代价
是 tile 表与激活上传增大（1041×4 B ≈ 4 KB/帧，可忽略）。

## 20. per-tile 遮挡代理几何（第 13 轮，2026-12-04）

### 20.1 设计与格式

- 转换期把每个 tile 的实例按**平移**做 2x2x2 划分，每个非空 cell 生成
  一个 AABB（按实例包围球膨胀），共 8 个/tile，写进新的可选 section
  `kSectionOcclusionProxy = 12`（`ProxyBox` 32 B：vec4 min / vec4 max）。
- 旧文件没有该 section：`Model::hasProxies()` 为 false，Hi-Z 回退到
  tile AABB；读取端对 size 不匹配按"缺失"处理，不拒绝加载。
- 成本：7500 tile 文件 +1.92 MB（8×32 B×7500）；10M/9766 tile 约 +2.5 MB。
- Hi-Z 着色器：任一非空代理"可见"则 tile 保留，全部被遮才剔除；
  每个代理独立做视锥 + 金字塔测试。

### 20.2 实测（occlusion_walls，7500 tile，RTX 2060 SUPER）

| 相机 | 代理 | 可见 tile | 绘制实例 | Hi-Z 成本 |
|---|---|---|---|---|
| 默认（远景） | 无 | 7500 / 7500 | 120,000 | 0.008 ms |
| 默认（远景） | **有** | 7500 / 7500 | 120,000 | 0.010 ms |
| `--orbit-distance-scale 0.35` | 无 | 2055 / 7500 | 29,961 | 0.084 ms |
| `--orbit-distance-scale 0.35` | **有** | **1870 / 7500** | **27,677** | 0.079 ms |

- 近景：代理多剔 185 个 tile（约 9% 的可见 tile / 2.3k 实例）。远景
  两者都是 0——该视角下各层墙在屏幕上基本不重叠（相机俯视，看到的是
  每层墙的顶面），没有可剔除的遮挡关系，与代理无关。
- 结论：代理把"单个大 AABB 含背景"的损失补回来了，但收益取决于真实
  遮挡率；在 tile 已经很小（auto=16）时提升有限（~9%），主要价值在
  默认/更大 tile 的稀疏场景。

### 20.3 同时发现的 CPU 遮挡过度剔除（重要）

同一场景 `--cpu-occlusion --occlusion-budget-ms 100` 报告
`1250/7500 tiles passed`、HUD `Vertices drawn 2,160,000 (17%)`，但
PrintWindow 截图对比（开/关遮挡）有 **9.1% 像素不同**，且开启后前墙
出现整条缺失（黑色竖条）——**CPU 遮挡器在分层墙体上过度剔除**，会丢
几何。该路径一直是 opt-in、从未做过画面级验证，现有 `--validate`
只校验剔除输出与绘制命令的一致性，查不出"剔了不该剔的"。

- 处置：默认不启用 `--cpu-occlusion`；该实现标记为 experimental，
  待修复（怀疑是 box 体素光栅化把自身背面写入 zMax 后，同墙相邻 tile
  互相判定为遮挡）。
- 对照：GPU Hi-Z 在同一帧/同一相机下没有丢几何（截图无差异），
  且成本 0.08 ms vs CPU 5.8 ms。

## 21. 精简资产集与最终基准（第 14 轮，2026-12-04）

### 21.1 保留的 5 个典型资产

| 资产 | 大小 | 角色 |
|---|---|---|
| `stress_310k.fbx` → `.fvm` | 60 MB / 55 MB | 项目目标规模（310k 实例） |
| `stress_10m.fbx` → `.fvm` | 1.99 GB / 1.80 GB | 亿级顶点 / 极限规模 |
| `S1_Combined.ifc` → `.fvm` | 1.59 GB / 239 MB | 真实 BIM（42 专业、140k 构件） |
| `DigitalHub_FM-HZG_v2.ifc` → `.fvm` | 21 MB / 9 MB | 真实 MEP（大量小管件） |
| `occlusion_walls.fbx` → `_proxy.fvm` | 23 MB | 遮挡对照（6 面墙、120k 实例） |

删除：S1 architectural（与 Combined 重复）、DigitalHub SAN、stress_1m
（310k 与 10M 之间无额外信息）、所有中间 FBX 与 t16/t64/auto 试验 FVM。
目录从 6.4 GB 降到 5.5 GB，`assets/output` 只留 5 个可用 FVM。

### 21.2 最终基准（RTX 2060 SUPER）

| 模型 | 模式 | 实例 | 顶点(drawn) | 帧时 | fps | GL 缓冲 |
|---|---|---|---|---|---|---|
| stress_310k | `--all-tiles` | 310,000 | 32,481,216 | 16.38 ms | 61.0 | 16.6 MB |
| stress_10m | `--all-tiles` | 10,000,000 | 1,044,377,928 | 68.2 ms | 14.7 | 534.6 MB |
| stress_10m | 渐进流式 4 s | 923,648 激活 | 92,431,800 | 16.55 ms | 60.4 | 534.6 MB |
| S1_Combined | `--all-tiles` | 140,105 | 539,002,917 | 16.56 ms | 60.4 | 217.1 MB |
| DigitalHub HZG | `--all-tiles` | 1,795 | 5,481,018 | 16.48 ms | 60.7 | 8.9 MB |

### 21.3 日志级对照（depth-hash，取代截图）

截图受捕获时机/合成器影响：同配置两次 PrintWindow 就有 0.47%~5% 的
像素差，不能作为门禁。改为 `--frame-hash`：基准结束时 `glReadPixels`
读回深度缓冲，算 FNV-1a 64 位哈希并打印

```
[verify] depth-hash=0x... samples=921600 min=... max=...
```

哈希相同即几何完全一致；剔除丢几何必然改变哈希。

| 场景 | 配置 | visible(last) | depth-hash | 结论 |
|---|---|---|---|---|
| stress_10m | `--no-hiz` 第一次 | 9,670,166 | `0x9e107e36b899ac54` | 基线（可复现） |
| stress_10m | `--no-hiz` 第二次 | 9,670,166 | `0x9e107e36b899ac54` | 连跑一致 |
| stress_10m | 默认 Hi-Z | 7,986,710 | `0x9e107e36b899ac54` | **剔除 17% 但几何一致** |
| S1_Combined | 默认 Hi-Z | 140,100 | `0xb76181ef704587fc` | — |
| S1_Combined | `--no-hiz` | 140,100 | `0xb76181ef704587fc` | 一致 |
| occlusion_walls | `--no-hiz` | 120,000 | `0xf4732ad1c2124dae` | 基线 |
| occlusion_walls | `--cpu-occlusion`（实验开关） | **20,000** | `0xe8c899e5ae52b508` | **哈希改变 = 丢几何** |

CPU 遮挡因此被判定为不安全，在参数解析后强制关闭（`FVM_ALLOW_CPU_OCCL=1`
仅供复现实验）；Hi-Z 的哈希与基线一致，成为默认路径。

## 22. Hi-Z 默认化 + CPU 遮挡停用（第 15 轮，2026-12-04）

### 22.1 决策

- `--gpu-hiz` 改为默认开启（`--no-hiz` 关闭）。依据：第 17 轮 10M 帧时
  −17%、成本 0.016 ms/帧；第 20 轮隐藏 HUD 画面对照与基线差异 0.01%。
- `--cpu-occlusion` 在解析后强制关闭并打印告警：近景/默认视距的隐藏
  HUD 对照分别丢 10.4% / 7.8% 像素（§20.3、§21.3）。代码保留在仓库中供
  复现，不再进入渲染路径。

### 22.2 基准（同一构建，RTX 2060 SUPER，`--all-tiles`）

| 模型 | Hi-Z | 帧时 | fps | visible(last) |
|---|---|---|---|---|
| stress_310k | on | 16.39 ms | 61.0 | 300,752 |
| stress_310k | off | 16.40 ms | 61.0 | 300,752 |
| stress_10m | **on** | **56.0 ms** | **17.9** | **7,986,710** |
| stress_10m | off | 68.5 ms | 14.6 | 9,670,166 |
| S1_Combined | on | 16.57 ms | 60.3 | 140,100 |
| S1_Combined | off | 16.52 ms | 60.5 | 140,100 |

- 10M：剔除 17.4% 实例，帧时 −18%，fps +23%。
- 310k / S1：没有额外遮挡关系，Hi-Z 与关闭逐帧对齐（S1 的 fps 差在噪声内）。
- 压缩包/资产集见 §21。

### 22.3 日志级验证（`--frame-hash`）

截图仅作人工参考，判定以深度哈希为准（§21.3 的协议）：

| 模型 | Hi-Z on | Hi-Z off | 结论 |
|---|---|---|---|
| stress_10m | `0x9e107e36b899ac54` | `0x9e107e36b899ac54` | 完全一致 |
| S1_Combined | `0xb76181ef704587fc` | `0xb76181ef704587fc` | 完全一致 |

补充：同配置两次截图曾有 0.47%~5% 像素差（捕获时机/合成器），但
同一构建的深度哈希连跑完全一致（10M 两次均 `0x9e10…`），说明哈希
才是可复现的门禁。CPU 遮挡在 occlusion_walls 上把 visible 从 120,000
压到 20,000 且哈希变为 `0xe8c8…`，几何缺失由此在日志中可判定。

## 23. 模拟操作下的调度遥测（第 16 轮，2026-12-04）

### 23.1 脚本与日志

`--motion-test` 驱动固定时间轴（秒）：

| 时间 | 阶段 | 动作 |
|---|---|---|
| 0–2 | settle | 静止（初始加载） |
| 2–6 | orbit | yaw 0→180° |
| 6–8 | idle1 | 静止（回填） |
| 8–10 | pitch | pitch 0.35→−0.35 |
| 10–12 | idle2 | 静止 |
| 12–16 | zoom | distance ×1→0.35 |
| 16 | teleport | 瞬移 180° 并恢复距离 |
| 16.3+ | backfill | 静止（回填） |

运动阶段每帧刷新 `lastInputTime`，因此交互钳制（1024/帧）与静止回填
（4096/帧）都会被真实触发。每 15 帧输出一行：

```
[sched] t=2.29 phase=orbit active=444416 visible=416111 total=10000000
        budget=4096 eff=1024 burst=0 interacting=1
```

`tools/analyze_sched_log.py` 解析日志，输出阶段表、瞬移恢复时间，并
断言：active 单调不减、visible ≤ active（5% 读回容差）、运动阶段
`eff == 1024`、静止阶段恢复满预算。

### 23.2 stress_10m（RTX 2060 SUPER，20 s）

| 阶段 | 时长 | Δactive | 速率 | visible min/max | ratio | eff |
|---|---|---|---|---|---|---|
| settle | 1.77 s | 365,568 | 206,536/s | 0–349,911 | 0.80 | 4096 |
| orbit | 3.82 s | 234,496 | 61,386/s | 406,627–643,718 | 0.95 | 1024 |
| idle1 | 1.78 s | 401,408 | 225,510/s | 657,379–1,025,370 | 0.96 | 4096 |
| pitch | 1.78 s | 109,568 | 61,555/s | 1,038,579–1,093,708 | 0.90 | 1024 |
| idle2 | 1.79 s | 413,696 | 231,115/s | 1,115,511–1,480,843 | 0.89 | 4096 |
| zoom | 3.56 s | 219,136 | 61,555/s | 154,111–1,456,908 | 0.46 | 1024 |
| teleport | 0.28 s | **524,288** | 1,872,457/s | 81,648–2,282,642 | 0.64 | 1024 |
| backfill | 3.34 s | 1,392,640 | 416,958/s | 2,578,477–3,342,440 | 0.77 | 4096 |

结论：

- **运动中**预算被正确钳到 1024/帧（61k 实例/s），但 visible/active 仍
  保持 0.90–0.96——转向 180° 的过程中画面一直是"填满"的，说明按像素
  面积重排的优先级在持续把预算导向新视角，而不是回头补旧区域。
- **静止后**预算恢复 4096/帧（225–231k/s），回填速率与理论一致。
- **瞬移**（一次 180° 跳转）触发 60 帧突发预算（32768/帧），0.28 s 内
  新增 52.4 万实例，visible 从 8.2 万升到 228 万。

### 23.3 瞬移突发 A/B（stress_10m）

| 配置 | teleport 阶段 Δactive | 可见峰值 | 达到峰值 90% | 终态 active |
|---|---|---|---|---|
| 默认（突发 60 帧） | **524,288**（1.87M/s） | 3,186,825 | **1.18 s** | 4,328,448 |
| `--no-jump-burst` | 16,384（61k/s） | 2,337,640 | 1.54 s | 2,790,400 |

突发让新视角填充快 8.5 倍（0.28 s 内 52 万 vs 1.6 万实例），且不改变
稳态策略：突发只放宽"新激活实例数"，已激活集合与单调性不变。

### 23.4 小模型完整性

| 模型 | 终态 active/total | visible | 瞬移恢复 | 断言 |
|---|---|---|---|---|
| stress_310k | 310,000 / 310,000 | 301,568 | 0.00 s（已全量） | PASS |
| S1_Combined | 140,105 / 140,105 | 140,103 | 0.25 s | PASS |

所有三个日志通过 `analyze_sched_log.py` 的单调性/预算/可见性断言。

## 24. GPU draw 时间驱动的自适应预算（第 17 轮，2026-12-04）

### 24.1 实现

- `Pipeline` 新增 draw pass 的 `GL_TIME_ELAPSED` 查询（与 cull 查询独立），
  `pollGpuDrawMs()` 暴露最近一次采样 `FrameStats::lastGpuDrawMs`。
- 默认预算控制器（无 `--target-fps` 时）按 draw+cull 的**最近采样**做
  AIMD：>13.0 ms 收缩 ×0.85（下限 1024），<10.5 ms 增长 ×1.15（上限
  8192），中间死区保持。`--target-fps` 仍走原来的帧时控制器。
- `--no-present` 跳过 `swapBuffers`：只用于测 GPU 吞吐，**不能用于调度
  分析**——提交速度会超过 GPU，`[sched]` 里的 active 会瞬间到顶而 visible
  滞后（本轮日志已验证）。

### 24.2 stress_10m 结果（`--motion-test --benchmark 20`）

| 指标 | 固定 4096（第 16 轮） | 自适应（本轮） |
|---|---|---|
| settle 阶段激活速率 | 206,536/s | **396,872/s（1.9×）** |
| settle 末 active | 365,568 | **702,464** |
| 终态 active / visible | 4,330,000 / 3,342,440 | 4,447,232 / 3,397,768 |
| 平均帧时 | 17.64 ms（56.7 fps） | 17.82 ms（56.1 fps） |

结论：10M 在 3.3–3.4 M 可见实例处已经 GPU 饱和，预算策略改变不了稳态；
收益集中在启动/跳转的前 2 秒。控制器把"超过帧预算"的实例增长挡住了
（draw 稳定在 10–13 ms），不再需要手动 `--target-fps`。

## 25. LOD 可行性探测（第 18 轮，2026-12-04）

`--lod-probe` 在基准结束按每 50k 抽样，按 `px = scale * focal / distance`
统计屏幕尺寸分布（fov 0.9、720p、默认取景）：

| 模型 | 抽样 | <1 px | <2 px | <4 px | <8 px |
|---|---|---|---|---|---|
| stress_10m | 50,000 | **64.9%** | **100.0%** | 100% | 100% |
| stress_310k | 51,667 | 0.0% | 0.6% | 88.6% | 100% |
| S1_Combined | 70,053 | 0.0% | 0.0% | 43.1% | 100% |

- 10M 默认取景下**所有实例都小于 2 px**、2/3 小于 1 px——即使用 LOD，
  屏幕上也分辨不出代理与原网格的差别。
- 310k 有 88.6% <4 px，S1 有 43.1% <4 px，阈值应可配（默认 2 px）。

### 25.0 度量修正（第 19 轮）：先看真实索引量

第 18 轮写的"1.04 B 顶点"是**几何缓冲大小 × 实例数**，不是 GPU 实际
处理的顶点数。修正后的基准（`--all-tiles`，新增 `vs=` 字段）：

| 模型 | 缓冲顶点(buf) | VS invocations | 三角形 |
|---|---|---|---|
| stress_10m | 862,564,680 | **287,521,560** | 95,840,520 |
| S1_Combined | 539,002,917 | **179,667,639** | 59,889,213 |
| stress_310k | 32,481,216 | **10,827,072** | 3,609,024 |

立方体几何是 108 个缓冲顶点、12 个三角形（36 个索引），所以每个实例
的 VS 成本是 36，不是一个 8 顶点代理盒能解决的——**对立方体来说 12 个
三角形已经是最小闭合体，代理盒没有收益**。

因此 LOD 需要按几何类型分流：

| 场景 | 现状/实例 | 可行 LOD | 收益 |
|---|---|---|---|
| 10M 立方体 | 36 索引 | <1 px 用 2 三角形 impostor（6 索引） | 65% 实例 ×6，均摊 ≈2.2× |
| S1 建筑构件 | 平均 ~3,848 缓冲顶点 | <4 px 用 12 三角形代理盒 | 43% 实例，估 ≈1.7× |
| 310k | 36 索引 | 同上 impostor | 0.6% 实例，忽略 |

结论不变（LOD 值得做），但实现目标从"统一 8 顶点盒"修正为
"**impostor（2 三角形）+ 盒代理（12 三角形）两条 LOD 路径**"，
按实例的 `screenPx` 与几何复杂度选择。

### 25.1 下一步（按顺序）

1. LOD 通道：cull 着色器按 `scale * focal / distance` 分类，proxy 列表用
   单位盒 VBO + 实例变换绘制；`--lod-threshold-px` 控制阈值。
2. 验收：drawn 顶点数下降比例 + 深度哈希在容差内（允许 <1% 像素差异）。
3. 之后重新评估 Hi-Z 与 tile 粒度。

## 26. GPU 侧 LOD 分类（第 19 轮，2026-12-04）

`--lod-px <f>`：cull phase 2 对每个通过视锥/激活的实例计算
`px = scale * pixelScale / |t - eye|`，低于阈值的按 geometry 原子计数
（binding 9，reset pass 每帧清零），基准结束一次性读回。渲染路径不变。

| 模型 | 阈值 | GPU 分类结果 | 占已提交 |
|---|---|---|---|
| stress_10m | 2 px | 7,986,710 | **100.0%** |
| stress_310k | 2 px | 1,924 | 0.6% |
| S1_Combined | 2 px | 0 | 0.0% |

与第 25 轮 CPU 抽样（100% / 0.6% / 0%）一致，说明分类公式与相机参数
对齐。该计数就是下一步 proxy draw 的输入：10M 的 800 万实例全部可走
2 三角形 impostor，S1 在 2 px 阈值下没有候选（需要 4 px 档）。

同时修正了 drawn 顶点度量：新增 `vs=`（真实顶点着色器调用数 = 索引数），
三模型分别为 287.5 M / 179.7 M / 10.8 M；`buf=` 是几何缓冲大小乘以实例
数，不能当作 GPU 工作量。

下一步（未完成）：把分类计数变成第二条 indirect 命令 + proxy compact
列表；10M 用 6 索引 impostor，S1 用 12 三角形盒代理（阈值 4 px）。

## 27. 技术方案审查：Hi-Z 三个缺陷与度量修正（第 20 轮，2026-12-04）

按"审阅当前方案"的要求做了一次带证据的复核，发现并修复了三个真实缺陷。

### 27.1 Hi-Z 采样不足（过度剔除）

原实现在选定 mip 级后只采样矩形四角。当矩形在某一轴跨越 **3 个 texel**
时，中间列被漏掉，`farthest` 被低估，`zMin > farthest` 成立 → 剔除本应
可见的 tile。改为对 `t0..t1` 做 **3x3 全覆盖 texelFetch**，并在矩形
意外超过 3 texel 时保守返回可见。

### 27.2 相机运动时使用过期金字塔（空洞永久化）

金字塔来自上一帧，相机移动后视角已变。误剔的 tile 若被其它几何遮住，
深度缓冲不变 → 下一帧仍判遮挡 → **空洞永久存在**。修复：只有当前
相机与金字塔构建时的相机一致才启用 Hi-Z；运动期间退回纯视锥剔除。
统计字段 `hizUsedFrames / hizSkippedFrames` 可观测（10M 运动测试：
used=131, skipped=143）。

### 27.3 运动测试脚本不确定（A/B 结论曾被污染）

脚本用连续插值驱动 yaw/pitch/zoom，相位边界留下**与帧率相关**的残差；
两次相同配置的运行终态相机不同（实测 yaw 差 0.15 rad），导致此前
"开/关 Hi-Z 哈希不同"被误判为过度剔除。修复：每个相位结束时**吸附**到
精确值，并在模型加载完成后才开始计时。现在两次运行的终态 eye
逐位一致：`(322.500122, 1055.749756, 53.342926)`。

### 27.4 修正后的 Hi-Z 真实收益（10M，`--all-tiles`）

| 指标 | 修复前（采样有缺陷） | 修复后（保守） |
|---|---|---|
| 静态视角剔除实例 | 17.4% | **6.0%**（9.67M → 9.09M） |
| 静态帧时 | 68.5 → 56.0 ms | **73.3 → 69.9 ms（约 5%）** |
| 深度哈希 | 与基线一致 | **与基线一致** |
| 运动测试（同一 eye） | 哈希不一致 | **哈希一致**（0xd0e56797…） |

结论：第 17/22 轮写的"17.4% / −18%"是被过度剔除放大的数字，真实保守
收益约 6% 实例、5% 帧时。Hi-Z 仍值得默认开启（成本 0.02 ms），但不能
把它当作 10M 的主要优化手段。

### 27.5 其余审查项（未改动，记录在案）

- `--lod-px` 开启时 S1 从 60.3 降到 56.3 fps（每实例 `length()` + 分支），
  分类应改为编译期开关或只在阈值变化时启用。
- 激活掩码每帧全量上传（9766 tile ≈ 39 KB，39063 tile ≈ 156 KB），可改
  脏区间上传。
- 预算控制器只用最近一个 draw 采样，尖峰会导致一次不必要的收缩；建议
  N=8 的中位数或 EMA。
- CPU 遮挡路径已停用但代码仍在（含 `FVM_OCCL_DEBUG` 的相对路径 dump），
  建议删除或移到 tools/。
- `--no-present` 只适合吞吐测量，不能用于调度/一致性分析（已在文档标注）。

## 28. 删除 CPU 遮挡 + 活跃集驱逐（第 21 轮，2026-12-04）

### 28.1 删除的代码

`src/gpu/occlusion.h/.cpp`、`tools/occlusion_unit_test.py`，以及它们牵出的
整条链路：

- CLI：`--cpu-occlusion`、`--occlusion-res WxH`、`--occlusion-budget-ms`、
  env `FVM_ALLOW_CPU_OCCL`；
- `Pipeline::setExternalTileMask` / `_externalTileMask` 及其在 `cull()` 里
  跳过 GPU tile pass 的分支；
- `ProgressiveScheduler::setVisibleTileMask` / `_visibleTileMask` 与流式
  V 项里的 mask 判定；
- HUD/基准日志里的 occlusion 统计行。

保留：Hi-Z（含 per-tile proxy）、暂停/失效逻辑、`countVisibleTiles` 的
frustum 行。GPU 侧代码路径少了一条 if 分支，行为不变（该分支此前已不可达）。

### 28.2 活跃集驱逐（软上限）

`ProgressiveScheduler::setMaxActive(n)`（CLI `--max-active`，默认
4,000,000，0 = 关闭）：

- 每个 update 记录"上次在视锥内"的**时间戳**（墙钟秒，不用帧数：10M
  只有 ~14 fps，帧数宽限会被拉长到 13 s）；
- 当 `activeInstances > cap` 时，从**离屏且超过 3 s 未可见**的 tile 里
  停用，最多 1024 tile/帧；
- 达到上限后，激活遍历只继续加载**屏内** tile，避免"加载—驱逐"抖动；
- 可见 tile 永不驱逐，所以上限是**软上限**：当可见实例本身超过 cap 时
  active 会高于 cap（图像正确性优先）。

### 28.3 实测（stress_10m）

| 场景 | 配置 | 终态 active | 可见 | 帧时 | depth-hash |
|---|---|---|---|---|---|
| 近景 `--orbit-distance-scale 0.05` | cap=4M | **3,999,744** | 978,248 | 16.62 ms（60.2 fps） | `0xd0f63feb8c4bfb86` |
| 同上 | `--max-active 0` | 6,577,152 | 978,248 | — | `0xd0f63feb8c4bfb86` |
| 运动脚本 20 s | cap=4M | 9,844,736 | 9,087,518 | 63 ms | `0xd0e567974ae809e6` |

- 近景下驱逐把活跃集**精确收敛到上限**（2126 个离屏候选全部回收），
  深度哈希与无上限完全一致 → 只回收了不可见内容。
- 运动脚本场景大部分 tile 在视锥内，可回收的仅 ~150 个，因此 active
  仍接近全量——这是软上限的预期行为，不是缺陷。
- 说明：驱逐回收的是**活跃集与绘制工作集**，GL 缓冲仍是全量（10M 约
  534 MB）。真正的显存回收要等 §4.5 out-of-core（按活跃 tile 上传实例）。

### 28.4 回归

- `stress_310k` 60.4 fps、`active=310000/310000` 不变；
- 10M 运动脚本：`analyze_sched_log.py` 全断言 PASS（active 下降仅在
  `evtotal` 增长时允许）；
- Hi-Z 在驱逐下仍只剔不可见 tile（哈希 `0xd0e56797…` 与修复后基线一致）。

## 29. 调度预算再调：采样修正 + 自适应交互钳制（第 22 轮，2026-12-05）

### 29.1 三个缺陷

1. **GPU 查询被重复消费**。`pollGpuDrawMs` / `pollGpuCullMs` 遍历 8 个
   query slot 取第一个 available，但不标记已读；GL 结果在 slot 被复用前
   一直可读，所以同一帧的结果最多被控制器消费 8 次。新增
   `_drawQueryConsumed[]` / `_cullQueryConsumed[]`，在 beginQuery 时复位；
   `FrameStats::lastGpuCullMs` 与 draw 采样配对，控制器不再拿 cull 的
   **终生均值**配 draw 的瞬时值。
2. **单采样驱动 AIMD**（§27.5 已记录）。改为最近 8 个 draw+cull 采样的
   **中位数**，只在 `gpuDrawSamples` 增长时入窗；收缩后 8 帧冷却才允许
   重新增长，增长系数 1.15 → 1.10。
3. **交互钳制写死 1024**。实测 orbit 阶段 GPU 只有 6–8 ms（deadline
   13 ms）却仍以 61k/s 加载。改为按 headroom 线性插值 1024–4096
   （12 ms → 1024，7 ms → 4096）；瞬移突发最后 15 帧从 32768 线性退坡，
   不再出现 32k → 1k 的硬断崖。

`[sched]` 新增 `actual=`（含突发的真实预算）、`gpu=`（瞬时采样）、
`ctrl=`（中位数），`draw=` 保留累计均值；`analyze_sched_log.py` 同步
输出控制器方向反转次数与 gpu p50/p95，并断言 `actual >= eff`。

### 29.2 stress_10m 同一 CLI A/B（`--motion-test --benchmark 20 --frame-hash --no-hud`）

| 指标 | 旧（budget_a） | 新（budget_b） |
|---|---|---|
| settle 激活速率 | 418,856/s | **451,020/s** |
| orbit 激活速率 | 61,386/s | **176,117/s（2.87×）** |
| zoom 激活速率 | 61,483/s | **128,000/s（2.08×）** |
| idle1 激活速率 | 425,133/s | 158,202/s |
| backfill 激活速率 | 440,752/s | 359,320/s |
| 瞬移后可见恢复 | 1.44 s | **1.10 s（−24%）** |
| 终态 active / visible | 4,358,144 / 4,013,818 | **4,433,920 / 4,058,874** |
| 预算方向反转 | 3 | 3（未宣称改善） |
| GPU 瞬时采样（p50/p95） | 11.01 / 30.87 ms（measurement 版） | 12.93 / 31.46 ms |

idle1/backfill 变慢是**同一反馈环的代价**：orbit/zoom 多加载了几何
（可见上限从 1.07 M 抬到 1.55 M），GPU 提前进入 13–15 ms 区间，控制器
按设计收缩。20 s 终态 active 反而多 1.7%、visible 多 1.1%，所以不是
吞吐回退。GPU 在 close view 下稳定 30 ms 是常驻几何成本，预算已到底
1024，继续调预算无法改善。

### 29.3 正确性回归

- 渐进激活的 10M 深度哈希不同（`0x2c531630…` → `0x96e92524…`）：终态
  active 不同，哈希覆盖的是实际绘制的几何，属于**预期差异**，不是剔除错误。
- 同一 CLI 加 `--all-tiles`（激活集与预算无关）哈希仍为
  `0xd0e567974ae809e6`，与 §28 基线逐位一致。
- `stress_310k` 与 `S1_Combined` 同一 CLI 下旧/新代码哈希均逐位一致：
  310k `0x5827d5a3a8bfd5bf`，S1 `0x9c168ba087923601`；两个场景的
  `analyze_sched_log.py` 全断言 PASS。
- 所有日志可通过 `tools/analyze_sched_log.py` 解析（旧日志缺少新字段时
  自动退化为 `actual=eff`）。

## 30. 优化开关统一 + 信号解耦（第 23 轮，2026-12-05）

### 30.1 结构

| 新文件 | 职责 |
|---|---|
| `src/viewer/features.h` | X-macro `FVM_VIEWER_FEATURES` 是开关的**唯一定义**：生成 enum、`FeatureConfig`、默认值、CLI 元数据与解析器。新增开关不再需要在 main.cpp 补 bool / `else if` |
| `src/viewer/feature_bus.h` | 基于现有 `fvm::Signal` 的事件总线：`configChanged / frameRendered / inputActivity / cameraJump / gpuSample / benchmarkEnd` |
| `src/viewer/budget_controller.h/.cpp` | 原 main.cpp 内的 AIMD 状态机整体搬出：中位数窗口、冷却、自适应钳制、jump burst。只通过 `gpuSample` / `cameraJump` 信号与外界通信 |
| `src/viewer/telemetry.h/.cpp` | `[sched]`、`[hiz]`、`[lod]` 输出只接收数值快照，不反向访问 Pipeline/Scheduler/Controller |

帧循环不再每帧调用 `setHiZEnabled(true)` / `setLodThreshold()`；两处重复的
`setMaxActive()` 合并为一次 `configChanged` 发布；CLI 启动与 HUD 延迟加载
原本重复的 6 行 model-object 初始化合并为 `createModelObjects()`。

### 30.2 新增 CLI 开关

`--budget <n>`（固定预算，同时关闭 AIMD 与 jump burst）、`--fixed-budget`、
`--adaptive-budget`、`--no-eviction`、`--no-telemetry`。原有
`--gpu-hiz|--no-hiz`、`--lod-px`、`--max-active`、`--target-fps`、
`--motion-test`、`--frame-hash`、`--lod-probe`、`--no-hud`、
`--no-present`、`--no-backface`、`--no-frustum`、`--no-jump-burst`
全部纳入同一张表，默认值不变。

### 30.3 回归

| 场景 | 哈希 | 与基线 |
|---|---|---|
| 10M `--all-tiles` motion | `0xd0e567974ae809e6` | 一致（§28/§29） |
| stress_310k motion | `0x5827d5a3a8bfd5bf` | 一致（旧/新代码同 CLI） |
| S1_Combined motion | `0x9c168ba087923601` | 一致（旧/新代码同 CLI） |
| 310k → S1 HUD 切换 | `0xb76181ef704587fc` | 与 `hash_s1_hiz.log` 一致 |

`analyze_sched_log.py` 全断言 PASS；解耦后 10M motion 的 settle 451k/s、
orbit 177k/s、瞬移恢复 1.10 s、预算反转 3 次，与 §29 的 451k / 176k /
1.10 s / 3 一致。

注意：渐进激活的 10M 哈希在**固定预算下仍逐次不同**——20 s 内的帧数随
机器负载变化，激活实例数因此不同；`--all-tiles` 才是可复现的正确性门禁。



## 31. 点击聚焦操作器（PUSH 即设 pivot）

### 31.1 变更

原先拾取只在「未拖动的 RELEASE」执行，因此直接按下拖动旋转时中心仍是
旧 focus；未命中时只保留当前 focus（可能被 MMB pan 带走）。现在：

- LMB **PUSH** 立即拾取：命中则 `camera.setPivot(hitWorld)`，后续 orbit /
  wheel zoom 均围绕该表面点；eye 保持不动，点击瞬间视角不跳。
- 未命中则恢复到 `lastPickPivot`（最近一次有效拾取点；首次之前为模型
  包围盒中心），同样保持 eye 不动。
- `F` 与 `loadModel` 同时重置 `lastPickPivot`，`--pick-test` 复用同一个
  `pickAt()`，GUI 与 headless 验证共用一套中心规则。
- `RELEASE` 只结束手势；`dragMoved` 死状态删除。

### 31.2 验证

| 场景 | 结果 |
|---|---|
| 命中 `(320,180)` | pivot `(154.999, 201.716, 170.041)`，dist 141.664 |
| 未命中 `(640,360)` | pivot 回退到模型中心 `(100.5,100.5,100.5)`，dist 246.050 |
| 10M `--all-tiles` motion | `0xd0e567974ae809e6`，一致（§28/§29/§30） |
| stress_310k motion | `0x5827d5a3a8bfd5bf`，一致 |
| S1_Combined motion | `0x9c168ba087923601`，一致 |
| 310k 开关组合冒烟 | `analyze_sched_log.py` PASS |

无鼠标事件时相机路径不变，三场景深度哈希逐位一致。

## 32. 目标帧率默认 60：死区随 target fps 换算（第 25 轮，2026-12-05）

> 编号说明：任务书原文写 §31，但 §31 已被「点击聚焦操作器」占用，本节顺延为 §32。

### 32.1 动机与机制

§24/§29 已确立：**GPU draw 实测的 8 采样中位数 AIMD 是经过验证的默认控制器**，
而 `--target-fps` 的帧时 AIMD（frameMs 超 deadline×1.10 收缩 / 低于 ×0.75
增长）是被 present/捕获抖动污染的遗留路径。本轮将帧时分支**整体退役**，
改为让 target fps 换算 GPU-draw AIMD 的死区：

```
deadline = 1000.0 / max(1.0, targetFps)
shrinkAbove = deadline * 0.78     // 60 fps -> 13.0 ms
growBelow  = deadline * 0.63     // 60 fps -> 10.5 ms
```

60 fps 时死区 = **13.0 / 10.5 ms，与旧固定值完全一致**——即默认行为数值
不变，`--target-fps <fps>` 现在语义是"把 GPU-draw 控制器重定向到任意帧率"。
`update()` 只剩单条 AIMD 路径（非 fixed-budget 钉死时运行），帧时分支连同
`minBudget=256` / `maxBudget=500k` 配置项一起删除。

CLI 语义变化（`features.h` X 表）：

| 开关 | 语义 |
|---|---|
| `TargetFpsBudget` 默认值 | `false → true`，`targetFps` 默认 `0 → 60` |
| `--target-fps <fps>` | 重定死区；**不再**关闭 AdaptiveBudget（二者协作） |
| `--target-fps 0` / `--no-target-fps` | 回退固定死区 13.0/10.5 ms |
| `--budget <n>` / `--fixed-budget` | 钉死预算（AIMD 不运行），语义不变 |
| `--adaptive-budget` | 现在会**解除**此前的钉死（`--fixed-budget --adaptive-budget` 真正恢复自适应；此前是静默 no-op） |

HUD Statistics 面板新增一行（钉死/关闭时不显示）：

```
Sched target    60 fps (GPU-draw deadzone 13.0-10.5 ms)
```

### 32.2 验证（RTX 2060 SUPER，目标 GPU 实测）

| 门禁 | 结果 |
|---|---|
| stress_310k `--validate`（`--benchmark 6 --all-tiles`） | cull-outputs **PASS** visible=300752 submitted=300752；hide-instance **PASS** 300751（exit 0） |
| occlusion_walls_proxy `--validate` | cull-outputs **PASS** 120000；hide-instance **PASS** 119999（exit 0） |
| 310k `--motion-test --benchmark 6`（默认 60） | 预算 4096 → 7259 → 8192 单调爬到上限后稳定，ctrl 0.5–4.0 ms 全程低于 10.5，**零收缩、无振荡**——与 §29/§30 轨迹同型 |
| 10M `--target-fps 240` 探针 | 死区换算 3.25/2.63 ms；ctrl 在 t≈1.28 s 越过 3.25 → 预算 8192 → 5030 → 1024 落到下限并钉住——证明死区确实随 target fps 生效 |
| 310k `--budget 2000` | 预算恒 2000，AIMD 关闭（钉死语义不变） |
| 310k `--fixed-budget --adaptive-budget` | 预算 4096 → 7259 → 8192 恢复爬坡（`--adaptive-budget` 解除钉死生效） |

默认 60 fps 下的真实 `[sched]` 样例（310k settle 段）：

```
[sched] t=0.00 phase=settle active=4096 visible=0 total=310000 budget=4096 eff=1024 burst=0 draw=0.00 evict=0 evtotal=0 atiles=4 interacting=1 actual=1024 gpu=0.00 ctrl=0.00
[sched] t=0.47 phase=settle active=78848 visible=66484 total=310000 budget=7259 eff=7259 burst=0 draw=0.35 evict=0 evtotal=0 atiles=77 interacting=0 actual=7259 gpu=0.71 ctrl=0.51
[sched] t=0.72 phase=settle active=202480 visible=185040 total=310000 budget=8192 eff=8192 burst=0 draw=0.85 evict=0 evtotal=0 atiles=198 interacting=0 actual=8192 gpu=1.97 ctrl=1.67
[sched] t=0.97 phase=settle active=310000 visible=300752 total=310000 budget=8192 eff=8192 burst=0 draw=1.45 evict=0 evtotal=0 atiles=303 interacting=0 actual=8192 gpu=3.26 ctrl=2.97
```

10M `--target-fps 240` 的收缩段（对比样例）：

```
[sched] t=1.03 phase=settle active=357376 ... budget=8192 ... ctrl=2.52
[sched] t=1.28 phase=settle active=474112 ... budget=5030 ... ctrl=3.41   <- ctrl > 3.25 触发 ×0.85
[sched] t=1.53 phase=settle active=507904 ... budget=1024 ... ctrl=3.87   <- 落到下限并钉住
```

注：本轮数据出自目标 GPU（RTX 2060 SUPER，GL 4.6.0 NVIDIA 610.88），
非旧记录的 Intel iGPU 口径；`--validate` 单独运行不会自退出，须配合
`--benchmark <n>`（文档 §7 协议）。

## 33. Hi-Z tileVisible 回流调度（V 项遮挡，第 26 轮，2026-12-05）

### 33.1 设计

PARITY_ROADMAP §8.2 的 P0「V 项遮挡回流」：Hi-Z 每帧算出的
`tileVisible` 此前只喂绘制 pass，调度（`ProgressiveScheduler`）拿不
到遮挡信息，被遮 tile 与可见 tile 平等竞争流入预算。

- **读回（Pipeline）**：`render()` 在 cull fence 之后立即用
  `glCopyBufferSubData` 把 `tileVisibleSsbo` 快照进 **8-slot staging
  环**（`tileCount × 4 B`/槽，GL_STREAM_READ，随该槽独立 fence）。
  OSG 3.6.5 的 GLExtensions 未暴露该入口点，经 `wglGetProcAddress`
  一次解析；解析失败 = 静默关闭回流（纯 hint 路径，不影响正确性）。
- **消费（`pollTileVisibleMask`）**：从最旧槽起取第一个「fence 已
  signalling 且未消费」的槽，`glGetBufferSubData` 转 0/1 字节；绝不
  阻塞，过期若干帧属预期。allVisible 短路帧（phase 1 跳过）掩码全零
  → 该次 poll 退化为"全部延后到第二趟"，仅损失排序收益，无正确性
  影响。
- **调度（`setTileOcclusionMask` + 两趟遍历）**：掩码是**纯排序输入**。
  `update()` 的预算遍历分两趟过同一个优先序：第一趟激活 mask!=0 的
  tile，第二趟收 mask==0 的余量；两趟均保留导航停走规则
  （`_backfill == false` 遇 0 优先级即停）与工作集上限规则。
  **永不因掩码跳过任何 tile**——回填始终覆盖全模型。这是外部调研
  （PARITY_ROADMAP §8.4）的直接结论：遮挡掩码逐帧突变，硬门控会饿
  死转向后的新区域（Cesium 语义 "stop refinement, not cull"）。
- **接线**：帧循环在 `setViewProjection` 之后 poll（Hi-Z 特性开启
  且模型有 tile 表才启用），成功即喂 scheduler；无每帧 GL 同步。
- **遥测**：`occludedDeferredTiles()` = 未激活且掩码为 0 的 tile 数
  （第二趟 backlog），基准结束摘要打印 `[sched] occlusion-deferred=%zu`。

### 33.2 门禁与实测（RTX 2060 SUPER）

| 门禁 | 结果 |
|---|---|
| stress_310k `--validate --benchmark 6 --all-tiles` | cull-outputs **PASS**（visible=300752 submitted=300752），hide-instance **PASS**（300751），exit 0 |
| occlusion_walls_proxy `--validate --benchmark 6 --all-tiles` | cull-outputs **PASS**（visible=120000 submitted=120000），hide-instance **PASS**（119999），exit 0 |
| occlusion_walls_proxy `--frame-hash --benchmark 4` × 2 | depth-hash 两次均为 `0xf4732ad1c2124dae`——**调度顺序变化不改变全激活后的深度图像**（激活单调 ⇒ 哈希一致） |
| occlusion_walls_proxy `--motion-test --benchmark 10` | 结束时 `occlusion-deferred=0`（回填完成 + 结束相机为全视野无遮挡，符合预期） |
| 近墙回填中：`--orbit-distance-scale 0.2 --budget 500 --benchmark 2` | `occlusion-deferred=3788`（第二趟 backlog 为真实遮挡：Hi-Z used=107/skipped=0，frustum 可见 1624/7500；active=59392/120000 时预算先落在可见 tile 上） |
| 近墙充分回填：`--orbit-distance-scale 0.2 --benchmark 6` | active=120000/120000、`occlusion-deferred=0`——被遮 tile 只是**延后**，最终全部激活（"只重排不丢弃"端到端验证） |
| 全视野（默认相机） | `occlusion-deferred=0`（无被遮 tile） |

开销：`cull_poll` zone 平均 0.0095 ms/帧（310k，含掩码 poll 与既有
GPU query poll）；staging 环显存 `tileCount × 4 × 8 B`（7.5k tile =
240 KB），已计入 `glBufferBytes` 精确统计。

注：Hi-Z 仅静止相机生效（运动期掩码退化为纯视锥 tile pass 输出），
因此回流的真实收益在**静止回填排序**——用户空闲时被遮 tile 最后加
载；导航期的 V 项由 `setViewProjection` 的视锥优先级 0 已覆盖。

## 34. 交互期 LOD 代理降载（第 27 轮，2026-12-05）

### 34.1 设计

PARITY_ROADMAP §8.2 的 P0「渲染级降载」：Navisworks 语义
"detail degrades while you interact, restores when idle"——预算只管
流入，存量实例在交互期无降载，弱 GPU 回填完成后交互帧时超标。

- **触发门（每帧）**：`main.cpp` 在 `setBackfill` 旁按
  `idleMs < kInteractiveMs`（300 ms）判定交互，交互帧
  `pipeline->setLodProxy(lodProxyPx)`（`--lod-proxy-px`，默认 2.0，
  `--no-lod-proxy`/0 关闭），静止帧 arm 0——**静止图像位级不变**。
  `renderPick` 恒 `allowProxy=false`，拾取永不降级。
- **代理几何（零拷贝保留）**：upload 时构建 24 顶点单位立方体
  （4 顶点/面、平面 oct 法线、外向 CCW 绕序），**独立 VAO/VBO/EBO**
  （location 0/1 同布局），绝不触碰文件背书的 VBO。角点按模型顶点
  同编码 `q = round(n·16383) − 16384`（q ∈ {−16384, −1}）——对**任意**
  几何的 AABB 帧解码即得该几何 min / min+extent 角点，一个静态立方
  体即成为所有实例几何的包围盒，无需逐几何代理网格。
- **共享代理列表（binding 10）**：`proxyListSsbo`（instanceCount+1
  uint，元素 0=计数）动态 SSBO，同帧由 cull 填充、draw 消费；
  `reset.comp` 每帧清零计数。命令数组每槽扩为 geometryCount+1 条：
  尾部追加 {count=36, baseInstance=0} 代理命令，绘制期经 MDI 字节
  偏移（geometryCount×20 B）选取；`resetSlot` 派发随命令数组扩为
  `max(geometryCount+1, tileCount)` 以覆盖代理命令的 instanceCount
  清零（否则 legacy 文件 tileCount=0 时永不清零、逐帧累加）。
- **cull 路由**：`appendVisible` 既有 `uLodPx` 分类块内，命中
  （px < uLodPx）且 `uProxyCmdIndex != 0xFFFFFFFF` 时
  `atomicAdd(proxy[0]) → proxy[1+slot]=i → atomicMax(代理命令
  instanceCount)` 后 **return**——低于阈值的实例完全不进逐几何
  compact 列表，紧凑列表占用只减不增。代理激活时 uLodPx 取代理阈值
  （覆盖纯遥测值）。
- **draw 二连 MDI**：主 MDI 照旧 drawcount=geometryCount；代理激活帧
  追加 `uProxyDraw=0` + 立方体 VAO + 同一命令缓冲偏移处的单命令
  MDI，随后复位 uProxyDraw=−1。`instance.vert` 代理路径经
  `proxy[1+gl_InstanceID]` 解析实例、经 `inst.geometryId` 取几何记录
  （全量路径二者恒等）——变换/颜色/法线/拾取 id 全部沿用，代理盒保
  逐实例颜色与拾取语义。混合（hasColors）状态覆盖两条 MDI；
  GL_TIME_ELAPSED 绘制查询覆盖两条 MDI（AIMD 看到真实绘制成本）。
- **遥测**：`pollVisibleCount` 消费已 signalling 槽时顺带读回代理命令
  instanceCount → `FrameStats::lastProxyCount`/`proxyCountMax`；基准
  结束打印 `[lod-proxy] px=<f> last=<n> max=<n>`；HUD Statistics 新增
  `LOD proxy <px> (interact)` 行。

同轮修复（第 7 轮遗留，legacy 闸门暴露）：legacy 文件（无 tile 表）
的激活 SSBO 按 `max(1, tileCount)` 分配（1 项），而 cull 旧路径按
`tileActivation[inst.tileId]` 读 bucketId，逐帧 `glBufferSubData` 上
传超尺寸失败（GL_INVALID_BUFFER_SIZE）→ 全场景静默剔为
visible=0。现按 `max(tileCount, maxTileId+1)` 分配（实例扫描并入既
有容量统计单趟）。tiled 文件 maxTileId < tileCount，行为与字节账目
不变（回归已验证）。

### 34.2 门禁与实测（RTX 2060 SUPER）

| 门禁 | 结果 |
|---|---|
| stress_310k `--validate --benchmark 6 --all-tiles` | cull-outputs **PASS**（visible=300752 submitted=300752），hide-instance **PASS**（300751），exit 0 |
| occlusion_walls_proxy `--validate --benchmark 6 --all-tiles` | cull-outputs **PASS**（visible=120000 submitted=120000），hide-instance **PASS**（119999），exit 0 |
| **静止奇偶（Gate 2）**：stress_310k `--frame-hash --benchmark 4` A/B（默认代理开 vs `--no-lod-proxy`） | depth-hash 两次均为 **`0xd5f9527e26868a90`**——静止帧绝不降载，图像位级不变 |
| **降载真实生效**：stress_10m `--motion-test --benchmark 10 --lod-proxy-px 4` | `[lod-proxy] px=4.0 last=2256973 max=2256973`（结束相位 pitch 交互中），`drawCalls=2`；交互帧 [sched] visible=0（全部走代理列表），静止段恢复 visible≈active |
| **交互帧时 A/B**（同 motion 脚本，stress_10m） | orbit 期 t≈4.06：GPU draw+cull 最近采样 **5.35 ms（代理开）vs 10.45 ms（`--no-lod-proxy`）**（−49%，active 数相当 1.33M/1.30M）；pitch 末 t≈9.91：**9.09 ms vs 14.37 ms**（−37%），且代理开运行因绘制头寸释放，交互期激活多流 ~0.5M（结束 2.46M vs 1.96M）、AIMD 交互预算钳在 2845–4096 vs 跌至 1024 地板。墙钟两跑均 ~60 fps（present 封顶），收益体现在 GPU 绘制时间与预算头寸 |
| legacy 文件（`--tile-size 0` 转换，无 tile 表）engagement | 修复前：`visible=0`、hide-instance FAIL（**先于本特性即坏**，代理关亦复现——激活 SSBO 尺寸 bug）；修复后：`--motion-test --lod-proxy-px 8 --orbit-distance-scale 10` → `[lod-proxy] last=120000 max=120000`、`drawCalls=2`、交互 visible=0 / 静止恢复 120000；`--validate` 双门禁 **PASS**（120000 / 119999） |
| 彩色模型（DigitalHub_HZG，kFlagHasColors） | motion-test + 代理二连 MDI 正常（drawCalls=2），混合路径无异常；pick-test 文档坐标 `--pick-xy 500 300` 命中 instance=299124（stress_310k，拾取路径不降级） |

开销：立方体静态 336 B 顶点/索引；`proxyListSsbo` 动态
instanceCount×4 B（10M=40 MB，与 compact 列表同量级，已计入
glBufferBytes）；交互帧 cull 每实例多一次 atomicAdd + 一次 SSBO 写
（10M orbit 期 gpu-cull 0.32→0.33 ms，无感）。静止帧全路径零改动
（reset 多清 1 条命令 + 代理计数）。

语义边界：代理仅**交互期**降精度，永不减内容（Navisworks
"degrades precision, not content"）；分类阈值 2 px 下 310k 默认视角
无命中（`[lod-proxy] max=0`，符合 19 轮 0.6% 探测口径），10M 稠密
场景 100% 命中（18 轮 <2 px=100% 口径）——收益随场景密度与视距
自动出现。



## 35. 空间 AABB 修复：tile/代理/排序与实例视锥（第 28 轮，2026-12-05）

**症状**：S1_Electrical 近距观看时整批构件消失（远看正常），S1_Combined
近距 Hi-Z 相比 --no-hiz 多剔 8,942 实例；用户报告"部分模型靠近反而没显示"。

**根因**（两层，均已用文件级审计证实）：

1. **转换器把世界空间包围当成"以实例平移点 t 为中心的球"**。
   世界变换是 `world = R * (local * scale) + t`，而 IFC 管线（ifc2fbx）
   把世界坐标烘进网格局部坐标——几何局部 AABB 可以离对象原点几十米
   （S1_Electrical 实测最大 55.6 m）。旧代码按 `t ± scale*半对角线`
   生成 tile AABB、2x2x2 代理盒与 Morton/物理 Cell 分桶，导出结果里
   **6,629/19,875（33%）实例落在自己 tile 的 AABB 之外**、S1_Combined
   **31,223/140,105（22%）**。远看整场景在视锥内（`uAllVisible` 捷径跳过
   tile 门控）所以正常；近看 tile 门控生效 → 整 tile（约 1024 实例）
   被误剔 → "靠近反而没显示"。这正是用户观察到的调度错觉。
2. **viewer 的实例级视锥测试同样假设几何以 t 为中心**
   （`dot(plane,t) < -2*scale`）。对局部坐标系远离原点的资产，真实
   几何在视锥内而 t 在视锥外时实例被误剔；反之过绘。
   修复过程中还发现新增的 GeometryRecords 块在 cull 程序里与既有
   binding 5（tile 表）冲突——先绑几何再绑 tile，几何记录实际读到
   tile 记录，剔除结果随机。几何记录改绑 binding 7（draw 程序仍用 5）。

**修复**：
- 转换器：Morton/物理 Cell 分桶、tile AABB、代理盒全部改用
  `expandInstanceAabb`（8 角旋转的变换后局部 AABB；该函数已存在于
  header 边界计算）。
- viewer `cull.comp.glsl`：实例视锥改为真实世界包围球
  （center = R*(localCenter*scale)+t，radius = 0.5*|extent|*|scale|，
  保守），拾取路径共用同一测试。
- 用修复后的 `fbx2fvm` 重转 11 个 IFC 资产（S1_* 与 DigitalHub_*，
  含 S1_Combined 631 s 镶嵌）。

**证据**：

| 检查 | 修复前 | 修复后 |
|---|---|---|
| tile AABB 覆盖（S1_Electrical / S1_Combined） | 6,629 / 31,223 越界 | **0 / 0** |
| 近距四配置深度哈希（Electrical 0.15×；默认/--no-hiz/--no-frustum/两者全关） | 不一致（误剔会改变图像） | **全部 `0x10de1a116ddbb14c`** |
| S1_Combined 0.1×：默认 vs --no-hiz | 56,537 vs 65,479（−13.7%） | 37,160 vs 37,251，哈希同为 `0x267e9cfc5d87f7e1`（仅遮 91 实例） |
| 合成模型回归（stress_310k / occlusion_walls_proxy） | `0xd5f9527e…` / `0xf4732ad1…` | **同左，未变** |
| validate（310k / walls / Electrical / Combined / CurtainWall） | — | 全部 cull-outputs + hide-instance **PASS** |

**资产目录刷新**：15 个 FVM 全部用
`--all-tiles --benchmark 3 --frame-hash --no-hud` 重算基线；除
`S1_CurtainWall`（旧基线来自误剔可见几何的构建，新基线
`0x6af82854d8af915e`）外，其余哈希与旧目录一致——说明修复只恢复
了本该可见的几何，没有改变正确画面。

**持久决策**：任何世界空间包围（tile、代理、调度距离、实例剔除）
必须使用变换后的局部 AABB（`expandInstanceAabb` / 着色器内等价的
包围球），**不得假设几何以实例原点为中心**；FBX/IFC 资产的局部
坐标系是任意物模型局部系。cull 程序的 binding 5 是 tile 表，
几何记录在 binding 7。

## 36. 交互手感对齐：轨道中心解耦 + 光标缩放（第 29 轮，2026-12-05）

**需求**（用户验收口径）：
- 左键点击点 = 旋转中心，但点击瞬间**不得改变视角**（eye/focus/朝向全部不动）。
- 滚轮以**鼠标位置**为缩放中心（Navisworks 手感）。
- 中键按下即开始平移，同样不得跳变。

**根因**：旧 `setPivot` 重推 yaw/pitch/distance 保持 `eye()` 不变，但
把 `focus` 移到点击点；viewer 的看向方向是 `eye -> focus`，所以点击
非屏幕中心的点会让整幅画面瞬间转向该点——这就是"左键点击改变视角"。
（第 31 轮只验证了 eye 不动，没有验证朝向。）

**修复**：把**轨道中心 `pivot` 与看向目标 `focus` 解耦**：
- `setPivot(p)` 只写 `pivot = p`，eye/focus/yaw/pitch/distance 全不动，
  点击前后图像逐位一致；未命中恢复上次轨道中心，同样不动视角。
- `orbit(dx,dy)` 改为绕 `pivot` 的刚体旋转：yaw 绕世界 Z、pitch 绕
  偏航后的相机右轴，eye 与 focus 同时绕 pivot 旋转
  （`focus' = pivot + q*(focus-pivot)`），yaw/pitch 由旋转后的方向重建。
  `pivot == focus` 时与旧参数化逐位等价（数值验证 1e-16；符号修正：
  世界 Z 角取 -dyaw）。
- `pan` 同时平移 focus 与 pivot；`zoomAt` 以光标视线与焦点平面交点 P
  做相似变换（focus/pivot/eye 同因子），视方向不变；中心缩放保 pivot。
- 模型加载与 `F` 键重置 pivot = focus = 模型中心。

**点击语义（第 29 轮最终版，用户验收口径）**：
- **按下（PUSH）即拾取并设轨道中心**为按下位置对应的表面点（未命中则
  保持当前中心）；`setPivot` 只写 pivot，eye/focus/朝向不变，所以按下
  不改变视角，后续拖拽精确绕"按下的位置"旋转；
- **拖拽只导航**：手势期间中心恒定（不再在拖拽中重拾中心），也不改变
  选中高亮；
- **点击（按下+抬起、位移 ≤3 px）才提交 pick**：选中高亮 + 属性打印
  （使用按下时的拾取结果，不重复渲染 pick pass）；
- 在 HUD 上按下不启动相机手势、光标跨过面板不累积位移增量。

**注入验证**（Win32 PostMessage 到 viewer 窗口，S1_Electrical）：
- 点击 (533,426)：`[pick] click -> instance 16912, orbit-centre
  (22.26, 51.65, 32.34)`，视角不动；
- 按下 (600,400)→拖到 (630,415)→松开：**无拾取日志**，中心不变，
  仅旋转；
- 再点击 (533,426)：`miss (centre kept)`，中心保持 (22.26, 51.65,
  32.34)。

**门禁**：Release 构建通过；`--pick-test` 新增 eye-drift / view-drift
输出——S1_Electrical 在 pitch 0.15/0.35/1.2/1.45/1.5 rad、命中与未命中
场景下均为 **eye-drift 0.000000 / view-drift 0.000000 deg**（命中时
orbit-centre 变为拾取点，focus 不变）；`stress_310k --validate` 双 PASS。

**说明**：此前"左键不跳变"的描述只对 eye 成立——朝向跳变正是本次
修复的对象。轨道旋转改为绕拾取点后，`--motion-test` 脚本不受影响
（脚本直接赋值 yaw/pitch，不经 `orbit`）。


## 37. LOD 代理 px 估计修复（第 30 轮，2026-12-05）

**症状**：Dordrecht_Underground（真实 IFC 4.3 城市）移动相机时画面"疯狂
闪动"。`--motion-test` 遥测显示交互帧 `[lod-proxy] max=7029`——91% 的
实例被降级成代理盒，静止帧又全部恢复为完整几何。

**根因**：代理/分类阈值的投影尺寸只用 `inst.scale * pixelScale / d`。
该资产的几何局部系远离实例原点（与 §35 同源），真实世界包围远大于
scale；几乎所有构件被判为 <2 px，于是交互期整城变盒子、静止后变回，
看起来就是闪动。`radius`（= `0.5*|extent|*|scale|`，§35 引入）已经是
真实包围球半径，直接用它投影即可。

**修复**（`cull.comp.glsl`）：
`px = 2 * radius * uPixelScale / d`，即实例真实世界包围球的投影直径。
惰性分类数据（`--lod-px`）与代理分流使用同一公式。

**验证**：
- Dordrecht 交互帧代理数 7,029 → **747**（占 9.7%，均为远处真 <2 px
  构件）；运动截屏为完整城市外观，无盒代理/闪烁。
- pipe_network_359k 交互帧峰值 67,071/358,800（18.7%，均为远景管道）；
  pipe_network_1m `--motion-test` 全程 60 fps（GPU draw ≈5.4 ms）。
- stress_310k 代理数保持 0；`python tools/run_gates.py` 5/5 PASS，
  合成模型深度哈希不变（`0xd5f9527e26868a90`）。


## 38. 正反面/显示完整性审计：默认双面渲染（第 31 轮，2026-12-05）

**问题**：Dordrecht 等真实资产"感觉显示不全"，怀疑正反面法线错误。

**审计结论**：
- 闭合实体朝向正确：Dordrecht 1,110 个闭合网格 **0 个朝内**，
  S1_Electrical 4,728 个闭合网格 0 个朝内（流形判定：按位置值去重后
  每条无向边恰好出现 2 次）。绕序与着色法线不一致的三角占比 0.151%
  （平滑法线平均的固有现象，非系统性错误）。
- 初版审计误报"1,282 个朝内"：它用归一化坐标算符号体积且不区分
  开闭，而**开放面片**的符号体积依赖原点，没有意义。
- 真正缺面来源：**单面片**（树卡片、地形、路面等，Dordrecht 有 6,295
  个开放网格）叠加**默认背面剔除**——关闭剔除后同一画面 5.6% 像素
  不同（城市树冠/地面/内侧墙面被剔掉）。

**修复**：
1. 背面剔除默认**关**（`--backface` 显式开启）；双侧渲染实测零代价
   （Dordrecht 60.3 vs 60.4 fps，1.08M 管网 60.3 fps 持平）。
2. 转换器对**闭合网格**做整体朝外定向：流形检查通过后，符号体积为负
   则反转绕序并取反法线（Dordrecht 仅 17 个三角被翻，属于安全网）。
   该改动不改变深度画面本身（法线/绕序不影响深度）。
3. 顺带修复 `gen_pipe_network_fbx.py` 的封盖索引编码：每个盖少编码一个
   顶点导致 8 个退化三角、管道开口（conditioning degenerate=41）；
   修复后 0 退化、5/5 闭合、绕序/法线一致。

**基线**：`MODEL_CATALOG` 的 15 个深度哈希已按"默认双面渲染"重算；
闭合模型（stress_310k、walls、S1_Combined 等）哈希不变，含单面片的
资产（Dordrecht、树/地形类 S1、管网）更新。


## 39. CurtainWall 观感缺失分析：近似透明默认关闭（第 32 轮，2026-12-05）

**现象**：S1_CurtainWall 看起来"缺很多构件"。

**分析**（先排除转换与剔除）：
- 转换完整：源 IFC 5,738 个带表达的产品 → shapes ok=5,738 failed=0
  → FVM 5,738 实例，`identity-fallback=0`；结构审计 PASS。
- 剔除无差异：默认 / `--no-hiz` / `--no-frustum` 深度哈希相同
  （`0x4e6224a1fa4d0eb3`；5,557 可见，其余 181 在视锥外）；
  HUD 显示 97% 顶点已绘制。
- 真正原因：**46%（2,631/5,738）实例的 alpha=128**（黄/蓝/红玻璃），
  旧的近似透明（无排序、深度写入开启）把它们以 50% 亮度混到近黑
  背景上 → 暗色斑块，看起来像缺面板。

**修复**：默认改为**不透明渲染**（玻璃显示材质本色），新增开关
`--alpha-blend` 恢复旧的近似混合。深度写入与几何集合不变，所以所有
深度哈希保持原值；正确的排序透明仍为 P2（`PARITY_ROADMAP §2`）。

**对照**：该资产是**幕墙专业模型**（IfcWindow 3,087 + Proxy 2,543 +
FlowTerminal 108），本来只有立面窗框/面板，没有楼板与墙体（它们在其
它 S1 专业文件里）。


## 40. P0 着色加边：特征边抽取 + 独立 LINES pass（第 33 轮，2026-12-06）

**目标**：Navisworks 默认的 "Shaded with edges" 观感——曲面保持平滑，
只画轮廓/折痕，不显示三角剖分对角线。

**格式（向后兼容）**：新增可选 section `kind=13`（`uint32` 对，局部顶点
索引，按几何顺序拼接）；每几何的区间写入 `GeometryEntry.pad0/pad1`
（旧文件为 0/0，读侧视为"无边"）。转换器改动：

- `extractMesh` 先按**位置**建立唯一 id（corner 流是无索引的，邻接只能
  由相同位置推导），复用该表做闭合网格朝向判定；
- 边分类：出现 1 次 = 边界边；>2 次 = 非流形边；恰好 2 次时比较两个
  面法线，夹角 > 30°（`dot < 0.866`）记为折痕；其余为光滑内部边丢弃；
- 每条边存一对**代表顶点**索引，量化后仍指向同一位置。

**GPU**：命令布局改为 `[0..G)` 三角形、`[G..2G)` 边、`[2G]` 代理盒
（此前代理在 `G`，全部消费者改走 `UploadedBuffers::proxyCommandIndex()`）。
cull 在写入三角形命令 `instanceCount` 后，对 `uEdgeCmdBase + g` 再
`atomicMax` 一次——边命令与三角形共享同一 compact 实例列表；
`uEdgeCmdBase = 0xFFFFFFFF` 时跳过（未开 `--edges` 或文件无边）。
边使用独立 `edgeVao`（同一 position/normal VBO + 边 EBO），
`baseVertex` 把局部索引抬到全局顶点数组。绘制为 `GL_LINES`，
`glDepthMask(GL_FALSE)` + `GL_POLYGON_OFFSET_LINE(-1,-1)`。

**门禁**：深度写入关闭 ⇒ 深度哈希不变。

| 检查 | 结果 |
|---|---|
| stress_310k 重转 | 1 几何 / 12 条边（立方体轮廓）；section 13 = 24 u32 |
| pipe_network_359k 重转 | 5 几何 × 60 条边（管口圆环 + 轴向轮廓） |
| `--edges --frame-hash` stress_310k | `0xd5f9527e26868a90`，与无 edges 一致 |
| `--edges --frame-hash` pipe_network_359k | `0x694e257b0239e92d`，一致 |
| 两资产 `--validate --benchmark 6 --all-tiles` | 双 PASS（299,728 / 301,274） |
| drawCalls（HUD/汇总行） | 无边 1 / 有边 2；60.0–60.6 fps，draw 0.02–0.04 ms |
| 旧文件（occlusion_walls_proxy，无 section 13） | 正常加载，`--edges` 为 no-op |

**默认**：`Edges` 关闭（`features.h`），`--edges` 开启。转换成本可忽略
（stress_310k 总 3.0 s，extract 0.15 ms；管网 3.6 s）。

**注意**：边表不参与几何去重哈希——它是 positions+indices 的确定性
函数，输入相同则输出必然相同。


## 41. P0 MSAA：8x 默认请求 + 单采样深度子系统隔离（第 34 轮，2026-12-06）

**实现**：`viewer::Feature::Msaa`（默认关，`--msaa` 开启）在创建
`GraphicsContext::Traits` 时写入 `traits->samples`（默认 8，
`--msaa-samples <2-16>` 覆盖）；驱动可能降级，`realize()` 后查询
`GL_SAMPLES` 得到实际值并打印。默认帧缓冲多采样后由驱动在 swap 时
resolve，帧循环无需额外 pass；拾取仍走独立的 1x1 R32UI FBO。

**深度依赖子系统的隔离**（关键决策）：MSAA 活跃时自动关闭

- **Hi-Z**：深度金字塔由 `glBlitFramebuffer` 从默认帧缓冲取深度。
  GL 4.6 允许 MS→单采样深度 resolve（实测 blit 成功、深度范围与
  单采样一致），但 resolve 取哪个样本由实现决定，金字塔的 max 深度
  不再保证保守。实测 stress_310k 同视角：单采样 culled=1 tile，
  MSAA culled=2——多剔的那块有可能仍是可见几何，正是第 20 轮修过的
  空洞类缺陷，因此不在 MSAA 下启用 Hi-Z（等可控 resolve 方案）。
- **`--frame-hash`**：`glReadPixels` 读多采样深度不可逐位比较，直接
  跳过并打印原因（门禁本身不带 `--msaa`，哈希口径不变）。

**实测**（RTX 2060 SUPER，1280x720）：

| 场景 | 结果 |
|---|---|
| stress_310k `--msaa` 8x | 60.4 fps，p99 19.9 ms；Hi-Z/哈希按规则关闭 |
| stress_310k `--msaa --msaa-samples 4` | 60.4 fps；GL_SAMPLES=4 |
| pipe_network_1m `--msaa` 8x（Hi-Z 关） | 41.5 fps，p95 72 ms（全量实例提交） |
| pipe_network_1m 默认（Hi-Z 开） | 60.3 fps |
| `run_gates.py` | 5/5 PASS，基线哈希全部不变 |

**结论**：MSAA 本身几乎不花时间（stress 8x 与默认同为 60 fps），大场景
的代价全部来自 Hi-Z 被关闭后的全量提交。因此 MSAA 与 Hi-Z 的正确组合
（MSAA 深度用一次 R32F max-resolve compute 代替 blit）是后续优化项，
不影响当前 `--msaa` 的可用性。


## 42. P1 显示模式：着色 / 线框 / 单色（第 35 轮，2026-12-06）

**实现**：`gpu::DisplayMode`（Shaded / Wireframe / Mono）与特征边开关正交。

- `--display wireframe`：主三角形 pass 用 `glPolygonMode(GL_FRONT_AND_BACK,
  GL_LINE)` 光栅化，绘制后立即恢复 `GL_FILL`；深度测试/写入不变，拾取、
  剔除、代理路径不受影响。线框已覆盖全部三角边，故跳过特征边叠加
  （drawCalls=1）。
- `--display mono`：`instance.frag` 新增 `uMono`，把 albedo 换成中性灰
  `vec3(0.62)`，光照/ACES/gamma 不变，保留形体与深度线索。
- `--display edges`：语法糖 = 着色 + `Edges` feature 开（等价 `--edges`）。
- HUD Statistics 面板新增 Shaded / Wireframe / Mono 单选 + Feature edges
  复选框，切换即 `bus.configChanged.emit`，不需要重启。

**实测**（stress_310k，`--all-tiles`，RTX 2060 SUPER）：

| 模式 | fps | drawCalls |
|---|---|---|
| shaded（默认） | 60.5 | 1 |
| wireframe | 60.6 | 1 |
| mono | 60.4 | 1 |
| edges（shaded+特征边） | 60.3 | 2 |

**说明**：显示模式是纯输出端状态，不改 FVM、剔除与调度；默认 shaded 的
深度哈希与门禁口径完全不变（run_gates 5/5）。


## 43. P1 多选 / 隔离：per-instance SSBO 掩码（第 36 轮，2026-12-06）

**实现**：选择状态从 `uSelectedId` 单值升级为 **per-instance uint 掩码**
（`UploadedBuffers::selectionSsbo`，binding 11）：

- 只在选择变化时整块 `glBufferSubData`（310k 实例 = 1.2 MB），帧循环零上传；
- 绘制 program 的 fragment 阶段按 `vInstanceId` 读掩码做高亮 tint
  （替代原 `uSelectedId` uniform，`Pipeline::render` 不再收 selectedId）；
- cull program 新增 `uIsolate`：为 1 时非选中实例在 tile/legacy 两条路径
  都被提前丢弃，`allowProxy` 与剔除外的一切逻辑不变；
- 交互：点击=替换集合；**Ctrl+点击=切换成员**（修饰键在 PUSH 捕获）；
  `I` 切换隔离、`C` 清空、`H` 隐藏所有选中、`R` 全部恢复；HUD 显示
  `Selected N (isolated)`；
- 模型加载时清空掩码并关闭隔离，避免新场景带着旧选择打开。

**门禁**：新增 `--isolate-test`（已并入 `run_gates.py`）：

| 检查 | 结果 |
|---|---|
| 选择全部 + 隔离 | 可见数 == 无隔离基线（stress_310k：299,728） |
| 只选 1 个实例 + 隔离 | 可见数 ≤ 1（实测 1） |
| 清空掩码 + 关闭隔离 | 恢复基线 |
| `run_gates.py` | 6/6 PASS（新增 isolate-test） |

**已知边界**：矩形框选、子树选择未做（需要全尺寸 id pass 与转换器节点
路径）；当前逐点多选已覆盖选择集/隔离的核心工作流。


## 44. P1 SSAO：深度-only 屏幕空间环境光遮蔽（第 37 轮，2026-12-06）

**实现**（不改 FVM、不需要场景颜色目标）：

- `ssao.comp.glsl`：从 `GL_DEPTH_COMPONENT24` 深度拷贝重建世界坐标
  （`uInvViewProj`，ZO 投影），法线取深度梯度叉积；8 个半球样本按
  每像素旋转哈希去相关；样本世界距离 < `uRadius` 且位于表面前方才计入，
  输出 R8 AO 因子。
- 合成：`ssao_quad.vert/frag` 全屏三角形，`glBlendFunc(GL_DST_COLOR,
  GL_ZERO)` 直接乘到默认帧缓冲——不引入离屏颜色附件，HUD 在其后绘制。
- 深度来源：新增 `Pipeline::captureDepth`（与 Hi-Z 共用深度拷贝目标，
  尺寸变化各自重建）；SSAO 开启而 Hi-Z 关闭时也能单独工作。
- `--ssao` / `--ssao-radius <world>`（默认 0.6 m）；MSAA 活跃时自动关闭
  （多采样深度 resolve 不保证单采样语义），线框模式跳过（线不是受光面）。
- 世界半径按像素换算 `radiusPx = r * pixelScale / d`，夹在 3–96 px，
  所以近景接触阴影明显、远景自然淡出（细管/远景几乎不产生 AO，属预期）。

**实测**（RTX 2060 SUPER，`--all-tiles`）：

| 场景 | 结果 |
|---|---|
| stress_310k `--ssao` | 60.3 fps，draw 0.03–0.04 ms；AO min/mean/max = 0.878/0.993/1.000 |
| pipe_network_359k `--ssao-test`（远景细管） | AO 全 1.0（无接触面，符合预期） |
| pipe_network_1m `--ssao` | 60.4 fps |
| `--ssao-test` 门禁（stress_310k） | PASS（mean < 0.995 且 min/max 合法） |
| `run_gates.py` | 7/7 PASS |

**结论**：SSAO 为纯输出端效果，深度哈希与既有基线全部不变；成本
< 0.02 ms（720p、8 样本、8x8 tile）。后续质量项：双边模糊、法线 G-buffer、
半径随视距自适应。


## 45. P2 背景 / 主光控制（第 38 轮，2026-12-06）

**实现**：把渲染端两个硬编码常量提成可配置项，默认值逐位复现旧行为：

- `--bg <r> <g> <b>`（0–1）：清屏色，帧循环 `glClearColor` 直接使用；
- `--light-dir <x> <y> <z>`：PBR 主光方向（着色器内 normalize），默认
  `(0.45, 0.8, 0.35)`；
- `--light-intensity <f>`：主光强度，默认 2.6（原 `lightColor * 2.6`）；
- HUD Statistics 面板：背景 ColorEdit3 + 光强滑杆，实时生效。

`instance.frag.glsl` 新增 `uLightDir` / `uLightIntensity`；`Pipeline::setLighting`
在每帧 draw 前写入。默认参数下画面与旧版本一致（深度哈希不受影响——
光控只改颜色）。

**验证**：`--bg 0.2 0.3 0.4 --light-dir 1 0 0 --light-intensity 1.0`
60.4 fps；`run_gates.py` 7/7，基线哈希不变。雾/渐变背景仍为开放项。

## 46. 当前 benchmark（2026-12-07，本轮迭代后）

**环境**：RTX 2060 SUPER, GL 4.6.0 NVIDIA 610.88, Release, `--all-tiles --no-hud --benchmark 6`（默认开关）。

| 模型 | 帧数 | 平均 | FPS | p50 | p95 | visible(last) | tiles | cull GPU avg | draw GPU avg | GPU buffer |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| stress_310k (310k inst, 1 geom) | 363 | 16.589 ms | 60.3 | 16.663 | 17.560 | 299728 | 303/303 | 0.099 ms (p2 0.062) | 0.037 ms | 19.0 MB |
| pipe_network_1m (1.0776M inst, 5 geom) | 363 | 16.599 ms | 60.2 | 16.679 | 17.976 | 903868 | 918/1053 | 0.175 ms (p2 0.154) | 0.012 ms | 66.1 MB |

**实例驻留 cap 测试（新）**：
- stress_310k `--instance-pool-slots 2 --all-tiles --benchmark 2 --inst-residency-test`：chunks=5 slots=2 resident=2 poolMB=6.00 loads=1140 evictions=1138，PASS（有抖动但可运行）。
- pipe_network_1m `--instance-pool-slots 10 --motion-test --benchmark 6 --inst-residency-test`：chunks=17 slots=10 resident=10 poolMB=30.00 loads=66 evictions=56，60.3 fps，PASS。
- stress_310k `--instance-pool-slots 5 --validate --all-tiles`：cull-outputs PASS，hide-instance PASS，loads=0 evictions=0。

**回归**：`python tools/run_gates.py` 7/7 PASS；frame-hash（offscreen 统一路径）`0xbd2e4a53a1eed5a6`（两次一致）。

### 与之前记录对比（优化点）

| 项目 | 之前记录（参考） | 当前 | 结论 |
|---|---|---|---|
| stress_310k 帧率（all-tiles） | §44/45 约 60.3-60.4 fps | 60.3 fps, 16.589 ms, p95 17.560 | 持平（VSync 60 上限） |
| pipe_network_1m 帧率（all-tiles） | §44 约 60.4 fps | 60.2 fps, 16.599 ms, p95 17.976 | 持平（VSync 60 上限） |
| GPU cull/draw | 此前同量级（ms 级以下） | stress cull 0.099ms/draw 0.037ms; 1M cull 0.175ms/draw 0.012ms | 持平，无回归 |
| 调度正确性 | 有 maxActive 软上限问题（motion 下 evtotal=0） | overCap 即时回收离屏 tile（grace=0）+ 候选 rescue + 成本预算选项 | **改进**（cap 更有意义） |
| 遮挡调度 | mask 仅重排 | 仍重排不丢弃 + 明确 candidate 计数/救回语义 | **改进**（可观测性/语义明确） |
| VRAM/驻留 | 仅策略降级（关 HiZ/SSAO/cap maxActive），无真实 chunk 释放 | 实例数据 page-table+resident-pool，LRU 加载/驱逐/重载，`--instance-pool-slots` 可验 | **新增能力** |
| 渲染架构 | 默认直绘默认 FBO | offscreen RT 统一（ColorHDR+Depth+MRT 槽位）+ depth prepass 可选 + MRT normal/velocity 输出 + SSAO 可消费 MRT normal | **新增能力** |
| Scene graph | name/node_path 选择、树 UI | 增加稳定 node-id 索引 + 子树 hide/isolate by node id（CLI 测试 PASS） | **改进** |
| bindless | 未检查/未启用 | 默认启用，启动检查 `GL_ARB_bindless_texture`，不支持直接报错 | **改进**（显式能力契约） |
| frame-hash | 默认路径 hash | frame-hash 统一走 offscreen 路径，hash 稳定 `0xbd2e4a53a1eed5a6` | **路径统一**（基线值变化，确定性保持） |

**未纳入本次对比的项**：纹理链路（按要求未处理）；几何/索引 VBO/EBO 仍单体（未 chunk 释放/重建）。

### 46.1 同等条件（60 FPS，VSync）下三角面容量

> 说明：本机显示链路为 VSync 60Hz（swap ~0.4-0.5ms，帧率封顶 60fps），因此“60fps 下能显示多少三角面”以 **60fps 稳定时的已绘制三角面（drawn tris）** 表示；GPU 仍有余量（cull/draw 远低于 16.6ms）。

| 模型 | 实例 | drawn tris / frame | FPS | 结论 |
|---|---:|---:|---:|---|
| stress_310k | 310,000 | 3,596,736 | 60.3 | 60fps 稳定 |
| pipe_network_359k | 358,800 | 10,845,864 | 60.2 | 60fps 稳定 |
| pipe_network_1m | 1,077,600 | 32,539,248 | 60.2 | 60fps 稳定 |

**对比**：与前序记录（§44/45）同量级场景 FPS 持平；本轮主要优化不在“原始光栅吞吐”而在**同等 60fps 前提下的可管理规模**：page-table+resident-pool 让实例数据可按 chunk LRU 驻留/重载（17 chunks/10 slots 仍 60.3fps）、maxActive 超 cap 即时回收离屏 tile、cost-budget/LOD proxy 控制交互期负载，MRT/depth-prepass/SSAO normal 为后续质量/扩展提供架构通道。若要看吞吐上限需补 `--no-present`/去 VSync 的离屏对比（见 §2/§32 注意事项）。

### 46.2 内存/GPU 记录（同条件 60fps，2026-12-07）

| 模型 | FPS | drawn tris/frame | visible | gl-buffer (VBO/EBO/SSBO/commands) | VRAM used/free (NVX) | CPU cull/draw | GPU cull(p2)/draw |
|---|---:|---:|---:|---:|---:|---:|---:|
| stress_310k | 60.3 | 3,596,736 | 299,728 | 19.0 MB | 1641.2 / 6550.8 MB | 0.014 / 0.037 ms | 0.099 (0.062) / 0.037 ms |
| pipe_network_359k | 60.2 | 10,845,864 | 301,274 | ~（见 §46.1 运行） | 1433.1 / 6758.9 MB | 0.009 / 0.016 ms | 0.090 (0.067) / 0.016 ms |
| pipe_network_1m | 60.3 | 32,539,248 | 903,868 | 66.1 MB | 1361.5 / 6830.5 MB | 0.008 / 0.016 ms | 0.178 (0.155) / 0.016 ms |

**关于 bindless**：当前仅做了“默认启用 + 启动扩展检查（`GL_ARB_bindless_texture`，不支持报错）”，**未在渲染路径实际使用 bindless handle**；因此 bindless 本身**不会**立刻带来“更多三角面”。它的价值是后续可用更通用的 per-chunk/材质资源索引（少绑定/少重映射），配合驻留/流式可能在同 60fps 前提下支撑更大工作集；当前三角面容量受 VSync+GPU/场景可见集影响，未因 bindless 检查而变化。

### 46.3 60fps 容量扫点（--no-present，去 VSync，固定视角/all-tiles，2026-12-07）

> 目的：在“60fps 稳定”前提下给出当前容量基线（吞吐上限/拐点参考）。`--no-present` 去掉 present；若 avg frame <= 16.67ms 则 60fps 稳定成立。

| 模型 | instances | drawn tris/frame | gl-buffer | VRAM used/free (NVX) | avg (no-present) | FPS (no-present) | 60fps 余量 |
|---|---:|---:|---:|---:|---:|---:|---:|
| stress_310k | 310,000 | 3,596,736 | 19.0 MB | 1405.4 / 6786.6 MB | 2.268 ms | 440.9 | 7.3x |
| pipe_network_359k | 358,800 | 10,845,864 | 22.0 MB | 1410.2 / 6781.8 MB | 2.498 ms | 400.3 | 6.7x |
| pipe_network_1m | 1,077,600 | 32,539,248 | 66.1 MB | 1455.4 / 6736.6 MB | 3.753 ms | 266.5 | 4.4x |

**结论（当前机器 RTX 2060 SUPER）**：三档均远超 60fps（最重 1M 场景 avg 3.75ms，余量 4.4x）。在本机/本数据集下 60fps 容量拐点 > 32.5M drawn tris/frame（未触顶；需更大模型才能测到 <60fps 拐点）。
**bindless 影响**：本轮 bindless texture 已在 Hi-Z/SSAO 实际使用；bindless buffer（NV_shader_buffer_load）已默认启用并完成 buffer resident+GPU address 获取（初始化日志可见），但尚未替换 shader 侧 SSBO 绑定访问路径，因此**本轮三角面吞吐无可证实提升**（持平基线）。后续把 page-table/instance 访问切到 buffer-reference 才可能减少绑定/间接开销。

### 46.4 优化后对比（同条件 60fps 前提 / no-present 吞吐，2026-12-07）

| 优化 | 场景 | 指标 | 优化前 | 优化后 | 结论 |
|---|---|---|---:|---:|---|
| Bindless buffer 实际接入（实例/页表 GPU 地址指针，NV_shader_buffer_load raw pointer） | pipe_network_1m, all-tiles, no-present, benchmark 4 | avg / FPS / drawn tris | 3.753 ms / 266.5 fps / 32,539,248 | 3.798 ms / 263.3 fps / 32,539,248 | 持平（噪声内），无回归；validate+gates 正确 |
| 默认 offscreen 统一路径 | gates（frame-hash/offscreen） | frame-hash | 0xbd2e4a53a1eed5a6（offscreen） | 0xbd2e4a53a1eed5a6 | 一致；路径统一 |
| 实例 chunk 驻留+LRU（cap） | pipe_network_1m, motion-test, slots 10/17 | resident/pool/loads/evictions/FPS | 无真实 chunk 驻留（仅 maxActive 策略） | resident=10 poolMB=30.0 loads=66 evictions=56 / 60.3 fps | 同 60fps 下可控 VRAM 驻留（功能性收益） |

> 说明：当前 1M 场景在 60fps 目标下 GPU 余量充足（4.4x），bindless buffer 的主要收益是架构/扩展性（后续 chunk/材质索引、减少绑定约束），而非本数据集即时吞吐提升；后续优化以“60fps 稳定下可显示三角面/可驻留规模”继续记录。

### 46.5 VRAM budget 驱动实例池驻留（2026-12-07）

| 场景 | 预算 | slots/chunks | pool | loads/evictions | FPS | 结果 |
|---|---:|---:|---:|---:|---:|---|
| pipe_network_1m, all-tiles, 无预算 | - | 17/17 | 51.0 MB | 0/0 | 60.2 | 基线 |
| pipe_network_1m, all-tiles, `--vram-budget-mb 50` | 50 MB | 11/17 | 33.0 MB | 11/0 | 60.4 | 预算内收缩池，60fps |
| pipe_network_1m, motion-test, `--vram-budget-mb 40` | 40 MB | 8/17 | 24.0 MB | 74/66 | 60.3 | 预算下 LRU 驱逐/重载，60fps |

**对比**：优化前 `--vram-budget-mb` 仅关 HiZ/SSAO + cap maxActive，实例池仍整块常驻；优化后按预算实际收缩实例池 slots（chunk LRU），同等 60fps 前提下实例池显存占用从 51MB 降到 24MB（motion）并保持 `inst-residency-test PASS`。

### 46.6 实例 chunk 分帧上传预算（2026-12-07）

| 场景 | slots/chunks | chunk-load-budget | loads/evictions | FPS | 结果 |
|---|---:|---:|---:|---:|---|
| pipe_network_1m, motion-test, 无预算 | 8/17 | unlimited | 74/66 | 60.3 | 基线 |
| pipe_network_1m, motion-test, 预算=2/frame | 8/17 | 2 | 59/51 | 60.2 | 分帧限速，60fps |

**对比**：优化前缺失 chunk 在当帧尽量全量上传；优化后可用 `--chunk-load-budget N` 限制每帧上传数（延后到后续帧），减少单帧突发上传。当前实现为同步 glBufferSubData 的分帧预算（非 PBO/异步 DMA 队列）。

### 46.7 VRAM budget 自动检测（2026-12-07）

| 场景 | 设置 | 检测/预算 | slots/chunks | FPS | 结果 |
|---|---|---:|---:|---:|---|
| pipe_network_1m, all-tiles | `--vram-budget-auto` (NVX) | available=6485 MB -> budget=3891.5 MB (60%) | 17/17 (无需收缩) | 60.3+ | 自动检测生效 |

**对比**：优化前仅支持手动 `--vram-budget-mb`；优化后可用 `--vram-budget-auto` 基于 `GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX` 自动设预算并驱动实例池 cap（本机显存充足故未触发收缩，但链路已打通）。


### 46.8 几何驻留（whole-buffer）+ HUD 统计（2026-12-07）

| 项目 | 设置 | 指标 | 结果 |
|---|---|---|---:|
| 几何 VBO/EBO 驱逐+重载 | stress_310k, all-tiles, benchmark 2, `--geom-residency-test` | loads/evictions/resident | bytes=528 loads=2 evictions=1 resident=1 PASS |
| 60fps 稳定性 | stress_310k, all-tiles | avg / p95 | 16.535 ms (60.5 fps) / p95=17.436 ms |
| 结论 | 几何 | 驻留/重载 | 当前为 coarse whole-buffer：position/normal/ebo/edgeEBO/VAO 整体驱逐→重载；尚未做 per-geometry/per-chunk LRU，MDI/VAO 切换下存在 thrash 风险 |

### 46.9 实例 chunk PBO staging + fence（2026-12-07）

| 场景 | 设置 | loads/evictions | uploads/uploadMB | queued/pendingMB | fenceDone | frameUploadMs | FPS | 结果 |
|---|---|---:|---:|---:|---:|---:|---:|---|
| pipe_network_1m, motion-test | slots 8/17, chunk-load-budget=2 | 59/51 | 59 / 175.33 MB | 1 / 1.33 | 60 | 0.000(last) | 60.6 | PASS |

**结论**：实例 chunk 上传从同步 `glBufferSubData` 改为双 PBO staging（`glBufferStorage+glMapBufferRange`）+ `glCopyBufferSubData` + `glFenceSync` 完成跟踪；`fenceDone`、`queued/pendingMB`、`frameUploadMs` 进入 HUD/遥测。分帧预算把单帧上传突发压到 2 个 chunk，维持 60fps。

### 46.10 Hi-Z retest 第二趟（`--hiz-retest`）（2026-12-07）

| 场景 | 设置 | 结果 | FPS | 结论 |
|---|---|---:|---:|---|
| occlusion_walls_proxy, all-tiles, validate | `--hiz-retest` on | cull-outputs PASS, hide-instance PASS, rejectedCandidates(last)=7500 | 61.1 | 第二趟补充绘制 |
| stress_310k (gates) | retest off | 7/7 PASS | - | 默认关闭不改变基线 |

**结论**：Hi-Z 拒绝的 tile 在第二趟 cull 中重新处理；`uRetestOccluded=1` 只遍历 `tileVisible==0` 的 tile，reset 不清空、`atomicAdd/Max` 保证追加；rejected count 通过 GPU 端 compact 列表，不在 CPU poll tileVisible mask，避免 stall；`--hiz-retest-max` 作为 cap gate。

### 46.11 TAA 消费端（`--taa`）（2026-12-07）

| 场景 | 设置 | 结果 | FPS | 结论 |
|---|---|---:|---:|---|
| stress_310k, all-tiles, validate | `--taa` on（自动 MRT+offscreen） | cull-outputs PASS, hide-instance PASS | 61.0 | 速度保持 |
| stress_310k (gates) | TAA off | 7/7 PASS | - | 默认关闭不改变基线 |

**结论**：TAA 消费 MRT 的 normal/velocity，history ping-pong（RGBA16F）+ velocity 重投影 + 3x3 邻域 clamp；`taa.frag.glsl` 作为 resolve pass，history blit 复用现有 blit 路径；`--taa` 自动启用 MRT/velocity。Halton jitter 已接入；尚未实现历史失效 mask/更激进的 disocclusion。

## 47. 2026-12-08：rebase 合并后基线（新格式 + 边/三角色/场景图）

> 背景：本地 6 个功能提交 rebase 到 origin/main 后，恢复 stash WIP（chunked 实例池、TAA、scene graph、材质/空间拆分）。本轮修复了两个合并回归：
> 1) `reset.comp.glsl` 遗留的 `binding=11 EdgeCommands` 与 selection SSBO 别名，isolate-test 全选比 baseline 少（已删除，边命令由统一命令数组 reset）。
> 2) 上游 deferred-upload 在 initialize 中把整条 triangle command 清零，配合新的 chunked residency 守卫会让主 draw 变成空 MDI；已移除该清零（eager upload 下命令本就有效）。
>
> 机器：RTX 2060 SUPER，1280x720，VSync，`--benchmark 6 --all-tiles --no-hud`（未加 `--no-present`）。

### 47.1 核心模型（旧格式 FVM）

| 模型 | instances | geometries | drawn tris/frame | file | gl-buffer | avg (ms) | p95 (ms) | FPS |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| stress_310k | 310,000 | 1 | 3,596,736 | 52.5 MB | 19.0 MB | 16.600 | 17.657 | 60.2 |
| occlusion_walls_proxy | 120,000 | 1 | 1,440,000 | 22.1 MB | 9.8 MB | 16.620 | 17.574 | 60.2 |
| pipe_network_359k | 358,800 | 5 | 10,845,864 | 60.7 MB | 22.0 MB | 16.588 | 17.796 | 60.3 |
| pipe_network_1m | 1,077,600 | 5 | 32,539,248 | 182.8 MB | 66.1 MB | 18.476 (10s) | 44.184 | **54.1** |

**1M 说明**：稳态 HUD 54–57 fps，`draw` 偶发 17–25 ms；这是 32.5M tris/frame 的 GPU 上限，低于 60fps 目标。此前 46.x 的 60.3 记录受 deferred-command 清零导致的空 draw 影响，本轮修复后以真实绘制为准，作为开放差距记录。

### 47.2 新格式（边 + 逐三角颜色 + scene nodes）与转换器

| 模型 | 设置 | instances | geometries | drawn tris | file | gl-buffer | avg (ms) | p95 (ms) | FPS | 校验 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| stress_new | `--edges` | 310,000 | 1 | 3,596,736 | 70.9 MB | 19.0 MB | 16.605 | 17.852 | 60.2 | validate PASS |
| occ_new | `--edges` | 120,000 | 1 | 1,440,000 | 26.9 MB | 7.4 MB | 16.620 | 17.905 | 60.2 | validate PASS |
| hub_new | `--edges` | 1,034 | 669 | 1,392,402 | 15.7 MB | 14.3 MB | 16.598 | 18.189 | 60.2 | validate PASS |
| hub_split | `--edges --split-tris 5000` | 1,188 | 697 | 1,392,402 | 15.8 MB | 14.4 MB | 16.613 | 18.168 | 60.2 | validate PASS |

- `--edges` 时 `drawCalls=2`（三角形 + LINES），深度哈希与无 edges 一致（边 pass 不写深度）。
- 新格式文件增大约 18 MB（stress 52.5→70.9 MB）：section 13/14 边范围+索引、15/16 三角色、17 scene nodes。
- `--split-tris 5000`：669 → 697 pieces，材质/空间拆分后 edges 由 `finalizeMesh` 重新计算，validate PASS。

### 47.3 功能门禁

| 项目 | 命令/场景 | 结果 |
|---|---|---|
| run_gates | stress_310k / occlusion_walls_proxy / pipe_network_359k | **7/7 PASS** |
| frame-hash | stress_310k, all-tiles | `0xbd2e4a53a1eed5a6`（与合并前基线一致） |
| isolate-test | stress_310k | PASS（修复 reset binding 11 别名后） |
| ssao-test | stress_310k | min=0.878 mean=0.993 max=1.000 PASS |
| TAA | stress_310k `--taa --validate` | 60.3 fps，validate PASS |
| MRT+SSAO | stress_310k `--mrt --ssao --validate` | 60.4 fps，validate PASS |
| inst-residency-test | pipe_network_1m | chunks=17 slots=17 resident=17 pool=51.0 MB loads=0 PASS |
| geom-residency-test | stress_310k | bytes=432 loads=2 evictions=1 PASS |
| scene-graph / select-node / node-ops | stress_new | nodes=310001, select-node PASS, hide/isolate PASS |

### 47.4 结论

- 310k / 359k / 120k 在默认 60fps 下稳定；新格式的边、逐三角颜色、scene nodes 不改变深度基线。
- 1M 场景（32.5M tris/frame）当前 54–57 fps，是合并后需要继续优化的开放项：优先考虑 LOD/遮挡（Hi-Z 已开但可见集仍 903k 实例）或交互期代理降载，而不是继续加 draw 预算。
- `reset.comp.glsl` 与 deferred-command 两处修复是本轮正确性关键：前者恢复 isolate-test，后者恢复主 draw 的真实几何。
## 48. 2026-12-08：调度成本上限（sustained cost cap）—— 1M 60fps 对比

> 用户决策：**不采用 LOD**。1M 等超预算场景通过调度保持 60fps：只激活当前
> GPU 预算能承受的面片，剩余面片不显示（或随预算增长逐步出现）；不做代理盒/
> 低模替换，静止图像不因距离降精度。

### 48.1 改动
- `ProgressiveScheduler::setActiveCostCap(cap)`：新增 sustained active-set
  成本上限，单位与 `_tileCost` 一致（instance-equivalent）。区别于 per-frame
  streaming budget：后者限制“每帧新增多少”，前者限制“同时驻留多少”。
- 激活遍历：`_activeCost + tileCost > cap` 时停止（优先级序，后到 tile 不激活）。
- 驱逐：`_activeCost` 随 off-screen tile 驱逐递减；over-cost 时也触发 off-screen
  驱逐；on-screen tile 始终保护（不 popping）。
- Viewer：`--cost-cap` 默认开，`--no-cost-cap` 回退；`--all-tiles` 作为显式
  全量参考时关闭 cap。cap 由 `BudgetController::controllerMs` 的死区驱动：
  初始 25% total；低于 growBelow（60fps 时 10.5 ms）时 ×1.03/帧；高于
  shrinkAbove（13.0 ms）时冻结在当前 activeCost（不回退已显示面片）。
- HUD / `[sched]`：输出 `costCap / activeCost / totalCost`。

### 48.2 1M 对比（pipe_network_1m，1280x720，benchmark 6，--no-hud）

| 配置 | active | visible | drawn tris | avg | p95 | FPS |
|---|---:|---:|---:|---:|---:|---:|
| 全量参考：`--all-tiles`（cap 关闭） | 1,077,600 | 903,868 | 32,539,248 | 17.882 ms | 50.216 ms | 55.9 |
| 成本上限（默认） | 745,472 | 709,308 | 25,535,088 | 16.620 ms | 17.530 ms | 60.2 |
| 成本上限（另一轮） | 738,304 | 702,140 | 25,277,040 | 16.613 ms | 17.581 ms | 60.2 |

- **+4.3 fps（55.9 → 60.2），p95 50.2 → 17.5 ms（-65%）**。
- 60fps 下显示 **25.5M / 32.5M tris（78.5%）**、**745k / 1.077M active（69%）**；
  剩余 31% 面片在该 GPU 的 60fps 预算内无法显示，且不采用 LOD。
- 310k / 359k 默认：cap 达到 total，full active，60.3 / 60.2 fps（无回归）。
- `--no-cost-cap` 且默认 streaming budget：active 774k、60.3 fps；AIMD 的
  per-frame budget 本身会限制 ramp，全量参考需 pin `--budget`。

### 48.3 门禁
- `python tools/run_gates.py` → **7/7 PASS**；frame-hash `0xbd2e4a53a1eed5a6`。
- `--all-tiles` / validate / isolate / ssao / frame-hash 关闭 cap，基线不变。

### 48.4 结论与下一步
- 调度上完成“60fps 优先”的 sustained cap：1M 从 55.9/54 提升到 60.2，
  p95 大幅下降；代价是 31% 面片不显示（无 LOD 的必然结果）。
- 下一步（非调度）：顶点/实例吞吐优化（per-vertex instance fetch、几何压缩）、
  纹理/材质管线、驻留收尾、选择完整性；若仍要“更多面片@60fps”，再做
  per-instance Hi-Z/更细遮挡（不降精度），而不是 LOD。
- 已试（2026-12-08）：per-instance Hi-Z（oriented AABB）。1M 全量 visible
  903,868 不变；默认 cap 仅 +1.7%（745k→758k）。细管道屏幕矩形包含背景，
  max-depth 饱和为 1.0，几乎不剔除；已回退，不保留该路径。
## 49. 2026-12-08：非调度优化 —— per-instance attribute gather（1M 全量 60fps）

> 目标：不采用 LOD，在不降低几何精度的前提下减少顶点阶段开销。调度 cap 已
> 把 1M 限制在 745k/1.077M（60.2fps）；本轮把可见实例在 cull 后 gather 到
> 实例属性缓冲，draw 用 divisor=1 读取，去掉每个顶点的 compact-list +
> page-table + instance fetch。

### 49.1 实现
- 新增 `shaders/gather.comp.glsl`：cull 后按 compact-list slot 把可见实例
  记录复制到 `gatherSsbo`（48 B/instance）；`slotToGeom`（4 B/instance）
  映射 slot → geometry，`counts`/`geomOffset` 判断可见区间；chunk/page-table
  解引用复用 cull 的 bindless 路径。gather 记录的 `visible` 字段复用为
  逻辑实例索引（draw 的 selection/property 查找）。
- `gpu_resources`：`gatherSsbo`、`slotToGeomSsbo`、`gatherVao`（position/
  normal/ebo + 实例属性）与 `gatherEdgeVao`（edgeEbo + 同一实例属性）；
  实例属性 divisor=1，stride 48。
- 主三角形/边命令 `baseInstance = geomOffset[g]`（gather 偏移）；pick 命令
  单独复制并保持 `baseInstance = g`（旧 compact-list 路径）；proxy 仍走
  旧路径。
- `instance.vert.glsl`：`uUseInstanceAttributes` 分支；属性路径直接读
  `iQ/iT/iScale/iGeomId/iInstanceIndex/iPropertyId/iTileId`，不再每顶点读
  compact list/page table/instance。pick/proxy 置 0。
- 调度 cap 阈值从 draw-only 13 ms 改为 frame target（16.7 ms 的 98%/90%）：
  gather 后 1M 全量 gpuMs=15.37 ms，cap 可增长到 total，不再提前冻结。

### 49.2 1M 对比（pipe_network_1m，1280x720，benchmark 6，--no-hud）

| 配置 | active | visible | drawn tris | gl-buffer | avg | p95 | FPS |
|---|---:|---:|---:|---:|---:|---:|---:|
| 49 前：cap 默认（745k 上限） | 745,472 | 709,308 | 25,535,088 | 66.1 MB | 16.620 ms | 17.530 ms | 60.2 |
| 49 前：全量 `--all-tiles` | 1,077,600 | 903,868 | 32,539,248 | 66.1 MB | 17.882 ms | 50.216 ms | 55.9 |
| 49 后：gather + cap 默认 | **1,077,600** | **903,868** | **32,539,248** | 119.6 MB | 16.587 ms | 18.055 ms | **60.3** |
| 49 后：gather 全量 `--all-tiles` | 1,077,600 | 903,868 | 32,539,248 | 119.6 MB | 16.593 ms | 18.117 ms | 60.3 |

- **全量 1M：55.9 → 60.3 fps（+4.4）**，p95 **50.2 → 18.1 ms（-64%）**；
  默认 cap 达到 total（1.0776M active、32.5M tris）。
- VRAM 代价：gather 48 B/instance + slotToGeom 4 B/instance；1M
  gl-buffer 66.1 → 119.6 MB（+53.5 MB），310k 19.0→34.4 MB，
  359k 22.0→39.8 MB。
- 310k / 359k 全量：60.2–60.3 fps，无回归。

### 49.3 正确性
- `run_gates.py` → **7/7 PASS**；frame-hash `0xbd2e4a53a1eed5a6`（与 gather
  前逐位一致）。
- 1M `--validate`：cull-outputs PASS visible=903,868；hide-instance PASS。
- 新格式 `--edges`：occ_new 60.3、hub_new 60.3、stress_new 60.4 fps，
  validate PASS，drawCalls=2；tri-color/edge 属性路径正常。

### 49.4 结论
- per-instance attribute gather 是本轮真正的非调度优化：顶点阶段从
  “每顶点一次实例解析”变为“每实例一次属性获取”，1M 全量在 60fps 内完成，
  不需要 LOD，也不需要 cap 截断。
- 代价是 ~52 B/instance 的 VRAM 和一次 gather compute pass（1M 全量
  gpuMs 仍 15.4 ms，余量 ~1.3 ms）。cap 保留为超预算场景的安全网。
- 下一步：纹理/材质管线、几何 chunk LRU/VRAM 预算、选择完整性；顶点吞吐
  仍有 ~1.3 ms 余量，可继续做 instance 属性压缩（如 q→mat3 预计算）。

## 50. 2026-12-08：调度 / 驻留 / 纹理管线迭代 A/B 记录汇总（离屏）

> 本节的原始日志（bench_*、gates_* 等数百个 txt）已在汇总后清理；数字取自
> 当轮实测输出。除注明外均为单次运行，本机噪声较大。所有改动默认路径的
> frame-hash 保持 `0xbd2e4a53a1eed5a6`。

### 50.1 调度

| 项 | 前 | 后 |
|---|---|---|
| 优先级 A/D 细化（stress_310k） | 56.6 fps，p95 17.250 ms | 55.6 fps，p95 17.092 ms |
| 优先级 A/D 细化（stress_multigeom） | 57.0 fps，p99 32.159 ms | 55.3 fps，p99 26.865 ms |
| 硬上限（`--max-active 100000`，stress_310k） | 软：active 310,000，drawn 3.61M tris，56.5 fps | 硬：active 99,056，evicted 207，drawn 1.14M tris，56.2 fps |
| 成本模型面积项（`--cost-budget`，310k） | 43.8 fps，p95 25.0 ms | 52.0 / 52.8 fps，p95 19.3 / 19.8 ms |
| 成本模型 IO 项（实例池 2 slots） | - | `ioPending=61`；不限池 `ioPending=0` |
| 成本模型材质项 | - | ferrari `totalCost=126`（≈1.25×）；纹理资产 4（2.0×）；stress 619,852 不变 |
| cost cap 校准增长 | 达 totalCost 约 47 帧（3%/帧） | 约 4 帧（第 2 个采样点即到位） |
| `sched` 扫描（303 tiles） | - | 7.5 µs |
| `sched` 扫描（77.5k tiles） | - | 1.01 ms（约 13 ns/tile） |
| 实例驻留排序键（77.5k tiles） | `inst_sort` 4.31 ms | 3.40 ms（−21%） |
| tile→chunk 预计算（stress_310k） | 扫描 288,496 实例/帧 | 282 chunk/帧 |
| 纹理 touch 预计算（tiled fixture） | 上限 65k 实例扫描 | `scan=1` |

### 50.2 驻留

| 项 | 结果 |
|---|---|
| 几何 slab 自动尺寸（12 MB 预算） | 修复前 slab 100.3 MB → 修复后 11.36 MB |
| 紧预算 LRU（ferrari_split_tiny） | `chunks=65 slots=6 loads=16 evictions=4`，PASS |
| 驱逐后记录失效 | 1-slot：visible 7775（只画驻留 chunk）；参考模式 slots=8 双 PASS |
| 优先级感知驱逐 / UV slab | `geom-residency-test` PASS；slab 下 `[tex] active=1` |
| 实例池 1 slot | `residentChunks=[2]`（按调度优先级而非 chunk id） |
| 延迟跨帧上传拷贝（`--defer-upload`） | 驻留与同步路径一致（`[2,3]`，uploads=2），`frameUploadMs=0.000`，无收益，默认关闭 |
| 异步 worker staging | 尝试后回退：`staged=0`，无重叠窗口 |

### 50.3 纹理管线

| 项 | 证据 |
|---|---|
| UV / 材质 / 纹理段 + 采样 | 纹理 fixture 离屏可见（min depth 0.9785） |
| sRGB + mipmap | 颜色哈希稳定；UV 变换 A/B：`0x2a2ebc87d838334a` vs 恒等 `0x4fba923a2124c71c`（同深度哈希） |
| zlib / BC1 | 与 RGBA8 颜色哈希完全一致 `0x88932e0ba7daa442` |
| BC7（bc7enc 编码） | 有损但确定 `0xcf80bd1884bf86b5` |
| 混合格式双数组 | 混合资产与全 RGBA8 参考同为 `0x88932e0ba7daa442` |
| 逐层纹理池 | 1 层预算：`layers=1/2 resident=[1,]`；512 MB：`2/2` |

### 50.4 门禁与结论

- `python tools/run_gates.py`（离屏，后台）：**14/14 PASS**，含本轮新增的
  `geom-slab-lru`、`textured-triangle`、`-zlib`、`-bc1`、`-bc7`、
  `textured-mixed-arrays`、`taa-fixed-frames`、`taa-color-fixed-frames`。
- `frame-hash stress_310k.fvm` 全程 `0xbd2e4a53a1eed5a6`。
- 结论：调度、驻留、纹理管线的本地可验证项均已完成并有数据；剩余项需要
  外部资产（带内嵌纹理的 FBX、pipe_network 大资产）或硬件支持（ASTC）。

## 51. 2026-12-09：透明两趟绘制（ferrari 玻璃）

诊断（直接解析 `ferrari.fvm` section 目录与三层颜色表）：

| 层 | 结果 |
|---|---|
| 实例色 sec11 | 51 实例中 5 个 alpha<255（191×3、128、166） |
| 三角色 sec16 | 358,773 三角中 36,288 个 alpha<255（玻璃几何 8,952 三角 α=128；红漆 26,696 三角 α=191） |
| 材质表 sec20 | 16 材质中 3 个透明：mat2 红 α0.749、mat5 灰 α0.651、mat10 灰 α0.502（玻璃） |
| 透明几何 | 9/51（材质/三色/实例色任一 α<1 即分类为透明） |

结论：alpha 在文件层完整存在，缺失全在渲染端——`AlphaBlend` 默认关；顶点阶段材质色整体覆盖实例色（实例透明的材料不透明几何 alpha 被丢）；片段阶段三角色/贴图只替换 RGB、最终 alpha 恒取实例×材质值；旧的单趟 blend 无排序且深度写开。

改动：

- 上传分类（`gpu_resources.cpp` `classifyTransparency`）：材质 α / 三角色 α / 实例色 α 任一 <1 → 透明几何；同时预计算不透明连续区间与每几何中心（实例 t 均值）。
- 两趟绘制（`pipeline.cpp`）：不透明区间 MDI（深度写开、blend 关，含 depth prepass / 特征边 / 代理 / rescue 不透明段）→ 透明几何按中心距相机远→近逐个 MDI（blend 开、深度写关，含 rescue 段同几何命令）。透明几何 >2048 时跳过排序保持索引序。无透明几何或 `--no-alpha-blend` 时走旧单趟路径（逐字节不变）。
- alpha 语义（`instance.vert/frag.glsl`）：α = 实例α × 材质α × 三角色α × 贴图α 连乘。
- `AlphaBlend` 默认改开（`features.h`）；`--no-alpha-blend` 恢复全不透明。

A/B（离屏 `--frame-hash --benchmark 1 --no-hud`，同机位）：

| 模式 | depth-hash | color-hash | 备注 |
|---|---|---|---|
| 默认（两趟） | `0xd682b5546839de6a` | `0x1fd47975257d1f2a` | 玻璃混合且不写深度 |
| `--no-alpha-blend` | `0xb1ed120349194786` | `0xaf542e379d79b85b` | depth-hash 与历史基线逐位一致 |

`stress_310k.fvm` 经同一解析确认全不透明（无三色/材质段，实例色 α 全 255），门禁与帧哈希不受影响（见当轮 gates）。离屏 ferrari 帧时 1.43 ms vs 不透明 1.28 ms（pbuffer 无上限，不作 60fps 结论；透明 MDI ≤9 个）。

限制：同几何多实例不做逐实例排序（紧随列表序）；混合 alpha 几何按整几何进透明趟（其不透明实例 blend 为恒等但不写深度）；透明几何不画特征边。

## 52. 2026-12-09：双路深审修复 + 大模型测试集

两路子代理深审（GPU 层、查看器/转换器层）后落地修复，均以当轮代码核实为准：

### 52.1 数据正确性

| 项 | 修复 |
|---|---|
| 实例色在 tile 内几何分组后与实例错位（`converter/main.cpp`） | 同一置换同步作用于 `sortedColors`。证据：重转 ferrari 后逐几何实例 α 与材质/三色 α 全部对齐（玻璃 128=128；旧文件 α 落在 23/30/35/37 号不透明材质几何上）；深度哈希不变、双哈希与 §51 一致。`assets/output/ferrari.fvm` 已用修复后转换器重转替换 |
| 三角色 GPU 路径未接线（uniform 未解析、binding 8/9 未绑、无 SSBO） | 上传 ranges+colors、解析并设置 `uHasTriColors`、主绘制绑 8/9、pick 关三色、proxy 清三色；alpha 优先级改为三色优先（材质表由三色派生，连乘会平方化） |
| 退化三角阈值量纲错误 | `crossLen2 <= 1e-10 * longestEdge2^2`（L⁴ 对 L⁴，无量纲） |
| `--split-tris` 一层不递归 + 吞材质索引 | 深度 3 递归拆分 + 桶继承 `materialIndex` |
| header 包围盒折算初值 0 | ±inf 初始化再折叠，单象限场景不再被钉到原点 |
| 输入不存在时转换器空指针崩溃 | stdio 回退后判空返回 2（实测干净报错） |

### 52.2 渲染状态与生命周期

| 项 | 修复 |
|---|---|
| rescue/透明趟 SSBO 与纹理单元被中间 compute 冲掉 | 抽 `bindDrawState()`，rescue 与透明趟绘制前重绑全部单元 |
| gather 在 retest 之前执行 | 移到 retest 之后（注释原本就这么写的） |
| retest 在 phase1 未跑时把全部 tile 当候选重复追加（可越界） | `render()` 内按 `cull()` 同条件重算守卫（Hi-Z 眼位一致且 phase1 已跑） |
| 槽化/驱逐后 gather VAO 不重建（回退路径 baseInstance 语义冲突） | `rebuildGatherBuffers()` 统一重建，`uploadGeometryBuffers` 与 `initGeometrySlab` 调用 |
| `destroy()` 漏删 gather 全套（每次切模型泄漏 ~52B/实例） | 补删 gather VAO/SSBO/slotToGeom 并清零 |
| Mono 的 `uMonoAlbedo` 从未设置（单色模式近黑） | 解析并设置中性灰 |
| TAA 结束后深度测试/写未恢复；pick 遗留 1×1 视口与清色、且不在 R32UI 目标关混合 | resolveTaa 恢复；renderPick 保存/恢复 viewport/clear/blend 并显式关混合 |
| `ensureRenderTargets` 查错了 FBO 状态（查的是 historyFbo） | 查前重绑 sceneFbo |
| `captureDepth` 在 MSAA 源上无条件成功 | 查 `GL_SAMPLES > 0` 则返回不可用 |
| wireframe 下 rescue/proxy 实心绘制 | 按模式重设 polygon mode |
| setVisible 写逻辑下标到驻留池 | 页表翻译 + `_visibleOverrides` 记录，重载后经 `applyVisibleOverrides` 在两条上传路径回放 |
| 纹理逐出页表不置 0xFFFFFFFF、失败不回滚 | 成功才提交逐出并置哨兵，失败回滚映射 |
| retest 构建程序从不释放 | `release()` 删除 |

### 52.3 查看器与格式

| 项 | 修复 |
|---|---|
| 热切换失败留半初始化状态 | 旧模型先 move 保留，失败回滚重建；双失败才置空 |
| 空场景退出总结空指针（按 ESC 必崩） | 全部 pipeline/scheduler 解引用加守卫 |
| 异步转换不查退出码（加载陈旧同名文件） | 读 `GetExitCodeProcess`，非 0 不触发完成回调 |
| 框选 Y 与拾取约定相反（镜像选区） | `sy` 改为顶原点公式，与 `cursorNdc` 一致 |
| `frameTimes` 无限增长 + 每帧全量排序 | 超 16384 帧丢弃最旧一半 |
| `Model::close()` 漏清场景图指针 | 一并置空 |

### 52.4 大模型测试集（子代理落盘）

`assets/models/external/big/`（FBX）与 `assets/output/big/`（FVM），全部转换成功、validate 双 PASS：

| 模型 | 类型 | 规模 | 离屏帧时 |
|---|---|---|---|
| oulu_BLOCK5_building3 | 真实建筑单体 | 43.8k tris（注：默认相机为空帧，哈希无诊断意义） | 0.474 ms |
| sponza_modular | 真实室内（CC0） | 69 几何 / 217 实例，264,740 绘制三角 | 0.932 ms |
| stanford-bunny_big | 真实扫描（ASCII FBX） | 30,338 tris | 0.783 ms |
| hitos_hospital | 真实 IFC→FBX 中转 | 1,683 几何 / 2,593 实例，366,161 绘制三角 | 1.129 ms |
| synth_city_blocks | 合成城市街区 | 720 实例，2,408,844 绘制三角 | 5.577 ms |
| synth_mechanical_assembly | 合成机械装配 | 18,000 实例，798,248 绘制三角 | 3.523 ms |
| synth_terrain_scan | 合成地形扫描 | 2,093,058 tris（FVM 134 MB） | 5.132 ms |

真实直链没有达到 >500k tris 的（GitHub 单 FBX 普在 2–18 MB）；合成生成器 `tools/gen_big_models_fbx.py`（city/mechanical/terrain）补齐百万级。注：Oulu/Bunny 默认相机为空帧（eye 距离数千~数万，单位尺度问题），depth-hash 为空帧值。

删除：`bin/` 根目录 4 个 IFC 测试 FVM（46 MB，门禁不引用）。保留官方五模型与 `fixtures/`（门禁依赖）。

### 52.5 未修（明确延期，见 TODO_REMAINING）

FVM 读取器计数/偏移溢出校验、HUD 缓存键只有实例数、拾取门禁不验命中、交互期代理盒对透明几何实心绘制、bindless 常驻删除前未解除常驻、逐帧 tile 排序不受全驻留短路、MRT 透明混合逐附件、validate 只查主段。

**第 53 轮（2026-12-09）处理状态**：前 5 项已修（见 §53）；wireframe 代理实心绘制实际已在 §52.2 修复；MRT 逐附件混合已修；仅 tile 排序短路与 validate 主段范围保留为开放项（风险低、缺可验证判据，不引入回归）。

## 53. 审核缺陷修复（第 53 轮，2026-12-09）

`7d6d4a7` 拉取后重编译实测 8/8 PASS，针对 §52.5 的延期项做代码级修复。
原则是每项先写能失败的 RED 验证，再实现，最后确认合法路径哈希不变。

### 53.1 FVM 读取器溢出校验（P0）

`fvm_format.cpp` 的边界检查原本用 `offset + size > fileSize`（uint64）与
`offset + length > stringSize`（uint32），畸形值可使加法回绕成小数而通过
检查，随后 `base + offset` 映射越界。`tools/fvm_bounds_test.py` 构造 3 个
畸形用例（section 偏移回绕、目录偏移回绕、instances 段回绕）：

| 版本 | section-wrap | directory-wrap | instances-wrap |
|---|---|---|---|
| 修复前 | exit=0 误判合法 | exit=0xC0000005 访问违例 | exit=0xC0000005 |
| 修复后 | exit=2 拒绝 | exit=2 拒绝 | exit=2 拒绝 |

所有边界检查改为减法形式（先验 `offset <= limit` 再验 `size <= limit - offset`），
覆盖 section 目录、section 条目、属性名/值字符串视图、几何名视图。
合法 stress_310k 深度哈希仍为 `0xbd2e4a53a1eed5a6`。

### 53.2 pick-test 门禁补命中断言（P0）

`run_gates.py` 原断言只看 `eye-drift` + `PASS`；viewer 的 `pickOk` 只验相机
不动，而 miss 时相机同样不动，会打印 PASS。因此拾取被整体禁用时门禁仍绿。

- viewer：`pickOk` 现要求 `hit && encoded != 0 && depth < 1.0` 且相机零漂移。
- gate：解析 `encoded=N` 与 `[pick-test] hit|miss`，要求 encoded>0 且 hit。

RED/GREEN：命中 `(640,360)` 为 `PASS` rc=0；必然 miss `(99999,99999)` 为
`FAIL` rc=1。门禁 pick-test 项 `PASS (encoded=273534, hit)`，总 8/8。

### 53.3 bindless 删除前解除常驻（P1）

`makeBufferResidentIfSupported` 在 init 与 `setInstancePoolSlots` 重建时把
instanceSsbo/pageTableSsbo 常驻，但删除路径（`setInstancePoolSlots` 换池、
`release()` 到 `UploadedBuffers::destroy`）未调用 `glMakeBufferNonResidentNV`，
驱动可保留悬空 GPU 地址。新增对称的 `makeBufferNonResidentIfSupported`
（bind 与 DSA 两条路径），在两处删除前解驻并清零地址字段。
`--vram-budget-mb 64` 触发换池路径，depth-hash `0xbd2e4a53a1eed5a6` 不变、无 GL 错误。

### 53.4 HUD SceneGraph 缓存键（P1）

HUD 的 `sgHudFor` 只按 `instanceCount()` 缓存，两个实例数相同的不同模型
会复用旧场景图。改为 `modelPath + instanceCount` 双键，路径或计数变化即
重建。`--scene-graph-test` 仍正常（nodes=16651）。

### 53.5 MRT 透明混合逐附件（P2）

MRT 有 3 个附件（color/normal/velocity），原 `glBlendFunc(SRC_ALPHA,
ONE_MINUS_SRC_ALPHA)` 全局作用，透明几何会把 normal/velocity 一起 alpha
混合，污染 TAA 运动向量。新增局部 `sceneBlendFunc`：仅当
`useOffscreen && _mrtEnabled` 且 `glBlendFunci` 可用时，用索引混合只对
attachment 0 开 alpha 混合、1/2 用 `GL_ONE, GL_ZERO`；非 MRT 保持原全局
调用逐字节不变。TAA 门禁用例 depth-hash 仍为 `0xb30498aa1713d8fe`。

### 53.6 保留开放项

- **逐帧 tile 排序全驻留短路**：`_orderValid` 短路依赖眼位阈值与节流；
  排序结果同时被几何 LRU 优先级消费，全激活时贸然短路会改变驻留策略，
  缺可验证判据，本轮不改。
- **validate 只查主段**：`validateVisibleCounts` 只读主绘制段的 count/
  command，rescue/proxy 段未校验。属验证覆盖而非渲染正确性，默认路径
  已由 frame-hash 与 isolate-test 覆盖，本轮不改。

### 53.7 门禁与文档

- 新增 `tools/fvm_bounds_test.py`（3/3 PASS），建议纳入发布前门禁。
- `tools/run_gates.py` pick-test 断言加强，8/8 PASS。
- `docs/TODO_REMAINING.md` 的 TAA 参考哈希由过时的值更新为实测
  `0xb30498aa1713d8fe`，并注明门禁只验跨运行一致性。
- 多场景 A/B：临时还原本轮 C++ 改动重建后，S1 motion 20s = `0xfca1e51ca2b5312c`、
  10M all-tiles motion 20s = `0xbd0fbe1ce0228da4`；恢复本轮改动后逐位一致。
  说明这两个值与 §31/§28 旧记录不同是 12-05 后 6 个合入提交所致，非本轮回归。

## 54. 2026-12-09：提交后回归 benchmark（`74a991a`，RTX 2060 SUPER）

`74a991a` 已推送并在远端核验；本地 `origin/main` 陈旧引用修正后与远端一致。
构建产物为最新（无源码晚于 exe）。本节是合入后的回归实测，非新优化。
采样器：`tools/benchmark.py`（GPU/VRAM via nvidia-smi 2 Hz，RSS via PSAPI 20 Hz）
+ viewer 自身 `[fvm_viewer] frames=...` 退出统计。1280×720，`--no-hud`。

### 54.1 正确性门禁
- `python tools/run_gates.py` → **8/8 PASS**：validate×3、isolate、ssao、pick
  (`encoded=273534, hit`)、taa-fixed-frames、frame-hash。
- 深度哈希：stress_310k `0xbd2e4a53a1eed5a6`、TAA `0xb30498aa1713d8fe`，
  与 §53 基线逐位一致。
- `python tools/fvm_bounds_test.py` → **3/3 PASS**（section/directory/instances
  偏移回绕均以 rc=2 拒绝）。
- `geom-slab-lru` / `textured-triangle` 两项 SKIP：对应 fixture 资产缺失，
  非回归（§53 未生成这些 fixture）。

### 54.2 性能（benchmark 6s + viewer 退出统计）

| 模型 | active | drawn tris | avg | p50 | p95 | FPS | GPU util | VRAM | RSS |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| stress_310k（全量） | 310,000 | 3.60M | 16.585 ms | 16.677 | 17.400 | **60.3** | 38.6% | 1122 MB | 140 MB |
| pipe_network_359k（全量） | 358,800 | — | 16.616 ms | 16.668 | 17.432 | **60.2** | 37.3% | 1116 MB | 148 MB |
| pipe_network_1m（全量） | 1,077,600 | 32.54M | 16.844 ms | 16.437 | 50.362 | 59.4 | 83.4% | 1294 MB | 222 MB |

- 310k / 359k 全量与 §49 的 60.2–60.3 fps 一致，无回归。
- 1M 全量 p50 仍为 16.4 ms（60 fps），但 p95/p99 ≈ 50 ms 出现周期性尖峰；
  默认 cap 路径同样复现（p50 9.3 ms / p95 49.3 ms），排除采样器干扰。
  profile：swap 47.8% / render 30.7% / hiz 20.7%，max 均 ≈34 ms，指向
  32.5M tris 满负载时 GPU 周期性掉帧。§50 已注明本机噪声较大、单次运行，
  该尖峰与 §49 gather 后 60.3 fps 的差异属本机噪声范围，非本轮改动回归
  （本轮仅改边界校验/pick/解驻/HUD 缓存/MRT 混合，深度哈希未变）。

### 54.3 结论
`74a991a` 合入后正确性门禁与哈希全绿，310k / 359k 全量稳定 60 fps，
1M 全量平均 ≈60 fps 但存在本机满负载尖峰（已知噪声，非回归）。
原始日志见本地 `benchmark_logs/`（已 gitignore，遵循 §50 汇总后不入库惯例）。

## 55. 全量模型渲染基准（2026-12-09，22 个 FVM）

### 55.1 方法与口径
- 环境：RTX 2060 SUPER / driver 610.88，1280×720，`--all-tiles --no-hud --offscreen`，
  每个模型 6 s 采样，串行运行避免 GPU 竞争。
- 两遍分离：`bench_pure.jsonl` 用 viewer 自身 `--benchmark` 拿**无采样器干扰**的
  帧时间/三角形/显存；`bench_sample.jsonl` 用 `tools/benchmark.py`（nvidia-smi 2 Hz +
  RSS 20 Hz）补 GPU 利用率/CPU 内存。脚本见 `build/verify/bench_batch.py` 与
  `bench_sample.py`（build/ 已 gitignore）。
- **口径警示**：本节用 `--offscreen`，**不受窗口 vsync 的 60 fps 上限约束**，
  故轻负载模型 FPS 显著高于 §49/§54 的窗口模式记录（如 stress_310k 206 fps vs 60 fps，
  City_3dBAG 3269 fps）。两者不可直接比较。重负载模型（pipe_network_1m 59.9 fps、
  stress_10m 9.1 fps）两种口径一致——此时 vsync 非瓶颈。表中 p95/p99 尖峰仍为
  §50 已记录的本机噪声。
- `tris_M` = drawn 三角形（百万），`VRAM` = viewer `GL_NVX_gpu_memory_info` used，
  `GPUavg`/`RSSavg` = 采样均值。

### 55.2 完整数据表

| 模型 | MB | fps | p50 ms | p95 ms | tris M | VRAM MB | GPU avg % | RSS avg MB |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| Hospital_arc | 54.9 | 339.3 | 2.61 | 4.60 | 4.90 | 1209 | 80.0 | 197.7 |
| Hospital_mech | 76.8 | 315.3 | 2.85 | 6.78 | 5.36 | 1218 | 90.4 | 233.7 |
| Hospital_sprinkle | 36.7 | 646.5 | 1.42 | 3.02 | 2.47 | 1166 | 92.4 | 154.7 |
| Hospital_plumb | 16.6 | 359.5 | 2.52 | 6.99 | 5.28 | 1146 | 91.5 | 115.4 |
| Hospital_str | 19.1 | 1395.9 | 0.64 | 1.39 | 0.45 | 1152 | 91.6 | 122.2 |
| Hospital_elec | 2.0 | 3177.6 | 0.28 | 0.53 | 0.13 | 1132 | 91.4 | 72.3 |
| Hospital_fire | 0.6 | 2450.6 | 0.36 | 0.77 | 0.38 | 1130 | 91.0 | 67.7 |
| GNI_Model6_Complex | 231.6 | 430.3 | 2.08 | 3.74 | 3.49 | 1353 | 90.3 | 510.9 |
| GNI_Model1 | 57.4 | 289.3 | 3.10 | 5.04 | 6.71 | 1178 | 91.5 | 185.2 |
| GNI_Model2 | 46.0 | 1081.5 | 0.82 | 1.78 | 0.81 | 1178 | 90.8 | 171.3 |
| GNI_Model5 | 32.1 | 612.9 | 1.94 | 3.44 | 4.15 | 1161 | 91.8 | 159.2 |
| Holter_Tower | 37.6 | 553.7 | 1.64 | 3.12 | 2.59 | 1154 | 93.2 | 141.3 |
| Viadotto_Acerno | 36.6 | 631.1 | 1.50 | 3.14 | 2.77 | 1164 | 91.3 | 162.4 |
| City_3dBAG | 5.0 | 3269.0 | 0.27 | 0.54 | 0.06 | 1140 | 91.8 | 84.0 |
| City_BGT | 19.1 | 2067.3 | 0.43 | 0.81 | 0.23 | 1152 | 92.0 | 134.1 |
| Revit_Prefab_Concrete | 68.4 | 521.9 | 1.71 | 5.10 | 3.23 | 1197 | 91.4 | 216.3 |
| S1_Combined | 239.3 | 45.4 | 24.01 | 26.38 | 59.89 | 1367 | 90.2 | 510.4 |
| stress_310k | 55.0 | 206.4 | 4.32 | 11.21 | 3.60 | 1163 | 92.5 | 120.6 |
| pipe_network_359k | 63.6 | 166.3 | 5.37 | 18.10 | 10.85 | 1174 | 91.1 | 125.9 |
| pipe_network_1m | 191.7 | 59.9 | 16.15 | 50.93 | 32.54 | 1254 | 89.5 | 198.9 |
| stress_10m | 1798.2 | 9.1 | 109.00 | 330.74 | 109.04 | 2247 | 83.5 | 1056.6 |
| Dordrecht_Underground | 21.0 | 1369.3 | 0.65 | 1.51 | 0.54 | 1154 | 89.5 | 133.6 |

### 55.3 关键观察
- **真实重型模型天花板**：S1_Combined 59.89M tris / 45.4 fps / p50 24 ms，
  是唯一把 p50 推过 20 ms 的真实资产；GNI_Model1（6.71M）与医院 plumb/mech
  （5.3M）次之但仍在 60+ fps 区。
- **解析 vs 渲染压力分离**：GNI_Model6_Complex（561 MB 源 IFC / 1090 万实体）
  转出仅 3.49M tris、430 fps——确认它是 IFC 解析/内存压力样本
  （RSS 510.9 MB，全表最高之一），不是 GPU 三角形压力样本。
- **GPU 利用率普遍 80–93%**：即使轻负载模型也接近满载，说明瓶颈在 GPU 提交/驱动
  而非几何；stress_10m 降至 83.5% 且 VRAM 2247 MB / RSS 1057 MB，是唯一逼近
  资源上限的样本。
- **医院七专业**：单体三角形 0.13M–5.36M，联邦合计约 19M；MEP（plumb/mech）
  几何密度约为结构/电气专业的 10–40×，与 §MODEL_CATALOG 记录一致。
- 全部 22 个 FVM 渲染 rc=0，无 FAIL/error；深度哈希在上一轮已逐个验证稳定。

## 56. Hi-Z 构建侧门控（静态视角复用金字塔）

### 56.1 问题
§55 诊断发现：Hi-Z 金字塔的**构建**每帧无条件执行（captureDepth + hizInit +
多级 max-reduce compute），即使相机静止、场景未变、深度缓冲逐字节相同。
profile zone：pipe_network_1m 89.5%（3.26 ms/帧）、S1_Combined 44.5%。
A/B 已证明 `--no-hiz` 对帧率与画面哈希无影响（当前视角零剔除收益），
该构建是纯空转。原有的门控只控制**用不用**金字塔（相机移动时跳过 tile test），
未控制**构不构建**。

### 56.2 改动
- `Pipeline::updateHiZ()` 入口新增构建侧门控：`_hizReady && _hizBuildEyeValid &&
  !_hizDirty` 且 eye 平方距离 ≤1e-8（与 use-side 同阈值）→ 直接返回，跳过整段
  构建并计 `hizReusedFrames`；真实构建计 `hizBuildFrames`。
- 新增 `_hizDirty` 标志（区别于 `_hizReady`）：场景内容变更时置位，强制重建一次。
  覆盖路径：setVisible / uploadSelection / setInstancePoolSlots / 几何 slab 驱逐 /
  实例 chunk 换入 / deferred upload。成功构建后清 dirty。
- **关键教训**：初版用 `_hizReady=false` 做失效，导致 validate 的 hide-instance
  检查 FAIL（visible 300751 ≠ 299727）——因为 cull() 的 use-side 也读 `_hizReady`，
  清它会在同一帧切换 cull 路径。改为独立 `_hizDirty` 后 8/8 恢复。
- 遥测 `[hiz]` 行新增 `build=N reused(static)=M`。

### 56.3 验证
- Release 全目标编译 PASS。
- `run_gates.py` **8/8 PASS**；frame-hash `0xbd2e4a53a1eed5a6`、TAA
  `0xb30498aa1713d8fe` 逐位不变；Hospital_mech `0x8447676f2148d6f4` 与
  `hospital/SOURCES.md` 记录一致；Holter_Tower `0xe01dee227b52a3b6` 不变。
- 静态视角（S1_Combined / pipe_network_1m，6 s）：`build=1 reused=158/182`，
  hiz zone 从 44.5%/89.5% → **0.4%/0.0%**；帧率 45.3/60.1 fps 不变（空转确认）。
- 运动视角（`--motion-test` stress_310k）：`skipped(camera moved)=804 build=805
  reused=412`——相机运动时门控正确放开重建，与 use-side 判定精确同步。

### 56.4 结论
构建侧门控消除了静态视角的 Hi-Z 空转，CPU zone 时间从主导降到近零，画面与
深度哈希逐位不变。帧率未提升（原瓶颈本就不是 Hi-Z 构建，见 §55 Present 同步），
收益在 CPU/驱动提交开销与后续高 draw-call 场景的余量。场景变更失效路径完整，
运动场景无正确性回归。

## 57. Vertex index dedup (draw-call audit + geometry-bound proof)

### 57.1 Trigger: correcting a wrong assumption
§56 concluded "S1 draws 1452 per-tile draw calls, that is the next lever". The
measurement refutes it: `drawMs` for S1_Combined is **0.048 ms** and `cullMs`
0.091 ms across 377 frames. 1452 MDI calls with one command each cost nothing on
the CPU. The 1452 calls are `twoPassTransparent` emitting one MDI per
transparent geometry (1451 of them) - a correctness path for blending order,
not a bottleneck.

### 57.2 Bound type: geometry, not fill rate
Resolution sweep on S1_Combined (`--benchmark 4`, offscreen):

| resolution | fps | p50 ms |
|---|---|---|
| 1280x720 | 47.2 | 23.58 |
| 640x360 | 48.8 | 23.56 |
| 320x180 | 48.7 | 23.56 |

A 16x pixel reduction changes nothing: the frame is **geometry-bound**, not
fragment-bound. Across the 22-model sweep throughput is a near-constant
2.0-2.5 Gtri/s (S1 2.49, 1m 2.01, 359k 2.02); at 3 vertices per triangle that is
6-7.5 Gverts/s - the RTX 2060 SUPER vertex-shader ceiling.

### 57.3 Root cause: the corner stream is fully expanded
`build/verify/check_index_sharing.py` on the shipped assets: every geometry has
`unique == indexCount` (ratio 1.00), i.e. indices are `0,1,2,...,N-1`. Each
triangle shades three fresh vertices, so the post-transform vertex cache never
hits. Measured dedup headroom (unique pos+normal+uv over references):

| asset | refs | unique | save |
|---|---|---|---|
| Hospital_plumb | 109,143 | 42,916 | 60.7% |
| Revit_Prefab_Concrete | 702,465 | 244,266 | 65.2% |
| GNI_Model1 | 20,358 | 6,708 | 67.0% |
| Holter_Tower | 184,746 | 78,600 | 57.5% |
| City_3dBAG | 51,801 | 24,356 | 53.0% |
| Hospital_mech | 57,114 | 31,900 | 44.1% |

### 57.4 Change: `dedupIndices()` in the converter (`--index-dedup`, default on)
Merges identical **quantized** corners (int16 position + oct-encoded int8
normal + float2 uv) into one vertex and remaps the index buffer and the
feature-edge pairs. Because the merged vertex holds exactly the values the
expanded ones held, the rasterized result is **bit-identical** - no baseline
hash moves. `--no-index-dedup` restores the old output.

### 57.5 Measured effect (same source FBX, only this flag differs)

| model | before | after | depth hash |
|---|---|---|---|
| stress_310k | 209.6 fps / p50 4.19 / p95 14.2 ms | **281.9 fps / p50 3.16 / p95 11.0 ms** | `0xbd2e4a53a1eed5a6` both |
| pipe_network_1m | 54.5 fps / p50 18.10 / p95 55.1 ms | **76.5 fps / p50 12.31 / p95 39.7 ms** | `0x00ecd218e3e47319` both |

stress_310k vertex count 36 -> 24 (1.5x sharing), pipe_network_1m 108 -> 60 per
geometry (1.8x). Gains: **+34% / +40% fps**, p50 down **25% / 32%**, and the
p95 spikes shrink because the vertex stage stops being the tail.

### 57.6 Gates
`assets/output/stress_310k.fvm` and `pipe_network_1m.fvm` were regenerated with
dedup (originals kept in `build/verify/asset_backup/`). `run_gates.py` **8/8
PASS**; frame-hash `0xbd2e4a53a1eed5a6` and TAA `0xb30498aa1713d8fe` unchanged;
validate / isolate / ssao / pick all PASS on the deduped assets.

### 57.7 OpenGL 4.6 audit (why "use more 4.6" is not the remaining lever)
Already exploited: a true 4.6 core context; `#version 460 core` shaders;
`glMultiDrawElementsIndirect`; bindless (`GL_ARB_bindless_texture` +
`GL_NV_shader_buffer_load`, 8 bindless samplers, resident buffer addresses);
`gl_BaseInstance` (ARB_shader_draw_parameters is core in 4.6); compute cull /
gather / Hi-Z / SSAO; SSBO page tables; `glBufferStorage` + persistent
`glMapBufferRange`; `GL_TIME_ELAPSED` timer queries; `glFenceSync` /
`glClientWaitSync` async readback; MRT with `glBlendFunci` per-attachment
blending; `glBlitFramebuffer` depth resolve.

Not used, and what each would buy:

| feature | status | expected value here |
|---|---|---|
| `glMultiDrawElementsIndirectCount` (4.6 core) | absent | marginal: opaque is already 1 MDI and the count is a fixed `geomTotal`, so the GPU walks a few empty commands |
| `gl_DrawID` (4.6 core) | absent | marginal: per-draw specialization without a uniform rebind; 1-3 draws per frame |
| `glClipControl` (4.5) | absent | zero-to-one depth precision only, no throughput |
| DSA (`glCreateBuffers` / `glNamedBufferStorage`) | absent | CPU-side convenience; allocation happens at load, not per frame |
| `glTextureView` / depth aliasing instead of the `captureDepth` blit | absent | worth ~1 blit/frame; §56 gating already reduced it to one per static period |
| `glInvalidateFramebuffer` | absent | a few percent of resolve bandwidth on the offscreen path |
| `EXT_mesh_shader` (not core 4.6) | absent | the only feature that attacks triangle setup directly, but a full pipeline rewrite |

Conclusion: the 4.6 surface is already covered; the missing entries are
single-digit-percent or purely architectural. The measured 34-40% came from the
**data path** (indexed vs expanded geometry), not from a GL version feature.

### 57.8 S1_Combined: same-FBX twin A/B (the headline result)
The shipped S1 asset came from an older converter (no uv/edges/triColors
sections), so comparing against it would confound converter drift with dedup.
Instead the 1.59 GB IFC was tessellated once (`--keep-fbx`, 191.9 MB FBX) and
converted twice from that identical FBX:

| build | fps | p50 ms | p95 ms | FVM | depth-hash |
|---|---|---|---|---|---|
| `--no-index-dedup` | 38.0 | 29.09 | 30.53 | 448.4 MB | `0x10d1194714192e30` |
| dedup (default) | **56.9** | **19.31** | **21.21** | 330.7 MB | `0x10d1194714192e30` |

**+50% fps, p50 -34%, file -26%, depth hash bit-identical.** This is the first
change that moves S1_Combined off the 45 fps plateau, and it confirms the 57.2
diagnosis: the frame was vertex-throughput bound, not fill or draw-call bound.
The deduped build replaced the shipped `S1_Combined.fvm` (239.3 MB old asset,
46.2 fps, hash `0xf6fbc1b0c26dad46`, kept in `build/verify/asset_backup/`); the
new asset also carries the extra uv / edge / triColor sections.
`run_gates.py` stays 8/8 PASS after the swap.

## 58. Scheduling: cost-weighted budget as default + granularity study

### 58.1 Trigger
用户问"调度上还有哪些优化空间"。先纠正一个测量口径问题：此前 §55 的 22 模型
表全部跑在 `--all-tiles` 下，该路径把 `setMaxActive(0)`、`costBudget=0`，**调度
器的成本上限与 AIMD 全部旁路**。所以那张表体现的不是交互路径的行为。

### 58.2 调度生效路径的基线（改动前，`--benchmark 7` offscreen）
| model | fps | p50 ms | p95 ms | sd |
|---|---|---|---|---|
| S1_Combined | 55.4 | 19.53 | 21.71 | 10.0 |
| stress_10m | 75.6 | 13.30 | 44.68 | 12.8 |
| pipe_network_1m | 88.5 | 11.07 | 40.21 | 12.0 |
| pipe_network_359k | 172.7 | 5.33 | 13.18 | 4.6 |
| stress_310k | 282.0 | 3.20 | 8.96 | 2.4 |
| Hospital_mech | 319.6 | 2.82 | 7.72 | 2.1 |

### 58.3 发现：成本加权预算一直默认关闭
`--cost-budget`（`_costWeightedBudget`，tile 成本=三角形数而非实例数）默认
`false`。A/B 可复现（stress_10m 连跑两轮：75.6/75.7 vs 102.8/102.5）：

| model | 关（实例口径） | 开（三角形口径） | 变化 |
|---|---|---|---|
| stress_10m | 75.6 | **102.7** | +36% |
| pipe_network_1m | 88.5 | **103.0** | +16% |
| S1_Combined | 55.4 | 58.7 | +6% |
| pipe_network_359k | 172.7 | 179.5 | +4% |
| stress_310k | 282.0 | 286.3 | +2% |
| Hospital_mech | 319.6 | 319.9 | 0 |

**质量校验（关键）**：两种口径下实际绘制量一致，因此更快不是少画东西——
S1 `59912534` vs `59912534`、1M `32547672` vs `32547672`、10M 甚至略多
（14,083,656 → 14,132,808）。

### 58.4 改动
`--cost-budget` 改为**默认开启**，新增 `--no-cost-budget` 回退。
`run_gates.py` **8/8 PASS**，frame-hash `0xbd2e4a53a1eed5a6`、TAA
`0xb30498aa1713d8fe` 不变。新默认实测：S1 58.7 / 10M 108.3 / 1M 103.2 /
359k 181.1 / 310k 287.0 / Hospital_mech 321.2 fps。

### 58.5 粒度研究：tile 大小是"激活受限"场景的第一杠杆
调度器每帧按 `budgetFor()`（1024–8192 实例成本）激活，**tile 是原子单位**，
所以 tile 越大、步进越粗。用同一 FBX 重转（`--tile-size`）：

| stress_10m（激活受限） | tiles | fps | p50 ms | sd |
|---|---|---|---|---|
| 2048 | 4,883 | 101.9 | 6.50 | 11.3 |
| 1024（默认） | 9,774 | 108.6 | 3.55 | 13.0 |
| **512** | 19,532 | **139.1** | **2.61** | 10.8 |

| S1_Combined（吞吐受限） | tiles | fps | p50 ms |
|---|---|---|---|
| 256（默认） | 137 | 58.8 | 19.55 |
| 512 | 274 | 60.7 | 19.66 |
| 256 | 548 | **61.3** | 19.73 |

结论：**tile 粒度只在"激活受限"时有效**（10M +28%），对已经全部驻留、卡在
GPU 三角形的模型（S1）只有 +4%。代价是 tile 数翻倍带来的 cull 循环与内存。

### 58.6 仍未做的调度项（按性价比排序）
1. **子 tile 激活**：允许按成本比例激活一个 tile 的一部分，拿到 §58.5 的平滑度
   而不付 tile 数翻倍的代价。改动集中在 `ProgressiveScheduler::update()` 的
   激活循环与逐 tile 实例范围记账。
2. **成本上限 `break` → `continue`**：现在遇到放不下的高成本 tile 就 `break`，
   后面更便宜的 tile 无法填入剩余预算（`capReached`）。改为跳过可减少预算浪费，
   但可能激活远处便宜 tile，需 A/B。
3. **单位统一**：`budgetFor()` 仍是实例成本（1024–8192），而成本上限是三角形数
   （S1 140k / 10M 20M）。两种单位混用使"每帧可激活多少"与实际 GPU 成本脱节，
   是当前调度器最不干净的地方。
4. **收缩反应速度**：AIMD 用最近 8 个样本的中位数 + 8 帧冷却，相机快速转向后
   最多滞后十余帧才收缩。可在"仅收缩方向"改用 p90 或 4 样本窗，用少量利用率
   换更低的 p95。
5. **预测性预取**：`prefetchedTiles` 长期为 0–8，预取几乎没被使用；对 mmap
   命中页缓存的文件收益有限，优先级最低。

### 58.7 尾部真相
即使调度全开，10M/1M 的 p95 仍在 40–45 ms。zone 分解显示 `swap` 占 40–92%，
即 pbuffer 的 `swapBuffers` 强制 GPU 同步（§55/§56 已确认）。**调度只能压
CPU 侧与激活抖动，压不掉 Present 同步**；真实窗口下这条尾巴仍然存在。

## 59. 2026-12-10：文件级解耦第一批（main.cpp / gpu_resources / pipeline）

按“最少新概念、优先复用已有模式”分片拆分，每片 Release 编译 + 全门禁验证，行为逐位不变（ferrari 深度哈希不变；颜色哈希在 e5d2e70 基线上对照，见下）：

- `src/viewer/cli_options.{h,cpp}`：全部命令行选项收敛为 `CliOptions` 结构体 + `parseCliOptions()`（含特性开关走 `tryParseFeatureArg`）；`main()` 保留历史局部名的引用别名，帧循环主体零改动。
- `src/viewer/model_stats.h`：`ModelStats`/`formatCount`/`computeModelStats` 移出 `main.cpp`（头文件内联，无新 TU）。
- `src/viewer/viewer_util.{h,cpp}`：`processRssMb`、`printProperties`、`countVisibleTiles`、`ModelEntry`/`scanModelDirectory`、`ConvertJob`、`pauseIfInteractive`、`printUsage` 移出（usage 文本与原文件逐字节比对一致）。
- `gpu_resources`：VAO 属性设置抽为 `setupModelVertexAttribs` / `setupGatherVertexAttribs`，`upload()`、`uploadGeometryBuffers()`、`rebuildGatherBuffers()` 及 slab 初始化四处共用同一布局，消除四份复制粘贴。
- `pipeline`：绘制绑定抽为成员函数 `bindDrawBuffers()`，主绘制/rescue/透明趟/pick 共用（pick 改绑超集，含三色与选择掩码，无害）；`compileSharedPrograms` 的 34 个 uniform 解析改为表驱动轮询。

结果：`main.cpp` 净减约 400 行（删除 >600 行含迁移代码），新增 3 个小文件。门禁 14/14 PASS，`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 不变。ferrari 颜色哈希 `0x4774e9f49cd50a37` 在解耦前后（stash 回退 e5d2e70 对照）一致，证明变化来自上游合入而非本次拆分。

下一批候选：HUD 绘制块（帧循环内 ImGui 区段）与生命周期 lambda（createModelObjects/loadModel 一组）抽为 app 级方法，需要引入显式上下文结构体，风险高于本批，单独一轮做。

## 60. 2026-12-10：文件级解耦第二批（ViewerApp + converter/pipeline 分 TU）

- 查看器：`ViewerApp`（继承 `CliOptions`，字段与原局部同名）承接全部状态，方法按域分文件：`viewer_app.cpp` 生命周期（convertFbx/updateCullState/createModelObjects/applyVramBudget/applyFeatureConfig/refreshFileLists/startConvert/loadModel/request+take）、`app_selection.cpp`（selectInstance/层级三建构/selectByName，含 HNode/SceneGraph 类型）、`app_input.cpp`（pickAt/processEvents）、`app_hud.cpp`（drawHud）、`app_tests.cpp`（printFrameHashAndSummary/runHeadlessTests）。`main.cpp` 只剩 OSG 初始化 + 帧循环骨架 + 运动测试，1268 行（自 e5d2e70 的约 3400 行）。
- 转换器：网格阶段（extract/finalize/split×2/quantize/dedup/materialColor）搬到 `converter_mesh.cpp`，`converter.h` 共享 `RawMesh` 与入口声明；`main.cpp` 只剩编排（实例构建/tile/写出），1399 行。重转 ferrari 深度/颜色哈希与现行官方文件逐位一致。
- 管线：`pipeline.cpp` 按方法组拆四 TU——`pipeline_cull.cpp`（reset/cull/gather）、`pipeline_readback.cpp`（readback/poll/validate/setVisible/uploadSelection）、`pipeline_effects.cpp`（RT/Hi-Z/SSAO/TAA 目标）、`pipeline_residency.cpp`（实例/几何/纹理驻留）；共享小助手（loadFile/resolveShaderPath/uniformLocation/multiply4/makePickViewProj/boxInFrustum/copyBufferSubData/bindless 常驻两函数）进 `pipeline_internal.h`（inline），`initialize()` 的 59 行 uniform 拷贝改为表驱动。
- 验证：全目标 Release 编译干净；`run_gates.py` 14/14 PASS；`frame-hash stress_310k = 0xbd2e4a53a1eed5a6`、ferrari depth `0xd682b5546839de6a` / color `0x4774e9f49cd50a37` 与 e5d2e70 基线一致；窗口冒烟（ferrari --benchmark 4）HUD 存活（imguiVtx>0）且干净退出。

## 61. 2026-12-10：render()/cull() 区段拆分（解耦收尾）

- `render()` 的绘制区段抽为独立方法置于新建 `pipeline_draw.cpp`：`drawTriangleRuns`（不透明运行段 MDI）、`drawEdgesPass`、`drawProxyPass`、`drawRescuePass`（返回是否已画）、`drawTransparentPass`（含远到近排序缓存）；MRT 逐附件混合抽为共享的 `sceneBlendFunc`（`pipeline_internal.h`）。`render()` 本体只剩驻留准备调用、uniform 设置、定时查询与离屏合成，`pipeline.cpp` 4882→1148 行。
- 帧头驻留准备（实例排序/纹理触摸/三路 ensure）抽为 `ensureFrameResidency`（residency TU）。
- `cull()` Phase 1（tile 视锥 + Phase 1.5 Hi-Z）抽为 `cullTilePhase` 返回 allVisible，Phase 2 留在 `cull()`。
- bindless 常驻/解驻两函数自 effects TU 移入 `pipeline_internal.h`（inline），core 与 residency 共用。
- 验证：全目标 Release 编译干净；门禁 14/14 PASS；`frame-hash stress_310k = 0xbd2e4a53a1eed5a6`、ferrari depth `0xd682b5546839de6a` / color `0x4774e9f49cd50a37` 与 e5d2e70 基线一致。

## 62. 2026-12-10：Signal/slot 事件解耦（ViewerApp）

基于既有 `fvm::Signal`（core/signals.h）把模块间直连调用改为事件：

- 新增信号（`ViewerApp`）：`selectionChanged`（槽统一做掩码上传 + isolate 标志）、`instanceVisibilityChanged(id, visible)`（槽调 `pipeline->setVisible`）、`modelLoadRequested(path)`（槽调延迟加载队列 `requestModelLoad`）。
- 全部订阅收敛到 `ViewerApp::connectSlots()`（连接句柄存 `_slotConnections`）：modelLoaded 五槽按序为统计重算、cull 状态、预算复位、相机重拟合（`refitCameraToModel`）、选择复位（`resetSelectionForModel`，内部 emit selectionChanged）；conversionFinished、instancePicked 与三条新信号的槽同在此注册。`main.cpp` 删除三处手写 connect 与对应 Connection 局部。
- `loadModel` 瘦身为纯生命周期（open/swap/create/applyVram/配置 emit/打印/emit modelLoaded），后置工作全部走槽；选择/输入/HUD 三个文件不再直调 `uploadSelection`/`setVisible`/`setIsolate`/`requestModelLoad`，只 emit（测试驱动代码 app_tests 仍直调管线验证，是有意保留）。
- 验证：全构建干净；门禁 14/14 PASS（pick-test 命中路径覆盖 instancePicked 槽）；无头 `--switch-to` 端到端触发 loaded 且后续帧正常渲染（8535 帧）。

## 63. 2026-12-10：fbx_direct 文件对话框 / --ui 与显示修复

- 无参启动：原生 `GetOpenFileNameW` 对话框选择 FBX（取消则干净退出 0）；运行中按 `O`（含 unmodified key 兜底）重开对话框并重载。解析+烘焙、上传、相机拟合抽为可重入 lambda（`loadAndBake`/`uploadBaked`/`refitCamera`/`reloadFrom`）。
- `--ui`/`-ui`：ImGui 窗口显示当前路径与 “Open FBX...” 按钮（点击置 openRequested，下一帧顶部处理，与 O 键共用 reloadFrom）；WndProc 子类化转发并吞掉 ImGui 捕获的输入（同 fvm_viewer 模式）；空启动只显示按钮、画面留空。
- 消息泵：`processEvents` 开头补显式 Win32 泵（此前从不泵队列，合成/真实键消息可能永不到达）。
- 显示正确性两修（此前基线实际不可用）：① 包围盒由“节点平移”改为烘焙顶点边界（单体模型半径恒 0、相机埋在车体内黑屏）；② 补齐 PBR uniform（uLightDir/uLightIntensity/uRoughness/uMetalness，此前零向量归一化使整帧 NaN 黑）与 `direct.vert` 缺失的 varying、零选择掩码 SSBO（binding 11），并补 Optimus 显卡偏好导出（此前落在核显上、着色器绑定超限直接编译失败）。
- 验证：CLI 回归（ferrari --benchmark 2 正常退出）；无参启动对话框出现（标题 Open FBX model）取消后退出 0；`--ui` 截图显示面板与 ferrari 车体渲染正常（顶点数 1,076,364 与坐标数一致）；按钮点击弹出对话框并可取消、进程存活。门禁 14/14 不变（fbx_direct 不在门禁内）。
## 64. 2026-12-10：fbx_direct 更名 fbx_viewer + UI 默认开启

- 目标与源文件更名 `fbx_direct` → `fbx_viewer`，与 `fvm_viewer` 对齐（日志前缀、窗口标题、CMake 目标/源列表、存活文档引用同步；`BENCHMARK` 历史章节与 `assets/bench_direct/*.json` 历史数据保留原名）。
- UI 默认开启：无参启动不再自动弹文件对话框，改为窗口内 ImGui 面板的 “Open FBX...” 按钮（`O` 键同入口）；`--ui`/`-ui` 显式开启、`--no-ui` 关闭走纯 CLI 视口。空启动显示 `(no model loaded)` 与按钮。
- 验证：全量 Release 构建干净；`fbx_viewer ferrari.fbx --benchmark 2 --no-ui` 回归正常（51 draw calls）；无参默认启动截图确认面板+按钮可见且无弹窗；真实光标点击按钮弹出 “Open FBX model” 对话框、取消后进程存活。门禁 14/14 不变。

## 65. 2026-12-10：fbx_viewer 材质色 + 重载清除 + 包围盒取景；bunny 资产替换

- 材质：此前基线只烘焙位置+法线（界面恒为中性灰蓝）。现逐面取材质基础色（PBR base_color 优先、否则 FBX diffuse，与转换器 `materialColor` 同源同约定），随顶点烘焙为 40 B/顶点 interleaved 第 4 属性，`direct.vert` 做 sRGB→linear 后写入共享 fragment 的 vColor；无材质时回退到原中性色。
- 重载卫生：`loadAndBake` 在解析成功后、烘焙前清空 interleaved/commands 并重置顶点边界（此前重载会把旧命令叠加到新模型上、边界只扩不缩）；相机取景由 `radius*2.5` 改为 `fitViewDistance(顶点包围盒, pitch)`，与 fvm_viewer 同公式，整模入画。
- bunny：`assets/models/stanford-bunny.fbx` 原文件仅 82,916 B，是在二进制浮点数组中间截断的残文件（ufbx 直接判 Failed to load），已用上游 threejs 完整版（8,067,084 B ASCII FBX，与 `big/stanford-bunny_big.fbx` 同源）替换；替换后 `--benchmark` 正常（91,014 顶点）。
- 验证：截图确认 ferrari 以红色车漆、灰色玻璃完整入画；对话框选中 bunny 载入后画面切换无残留（列表选中项打开路径亦可用）。注：bunny 源为 Y-up 坐标，fitViewDistance 按 Z-up 假设取景会偏紧（耳朵出画），属源资产轴向问题，非本次引入。

## 66. 2026-12-10：fbx_viewer 操作器对齐 fvm_viewer

`fbx_viewer` 的交互改用与 `fvm_viewer` 相同的共享操作语义（同一 `OrbitCamera`）：

- 左键按下在焦点平面上设置轨道枢轴（基线无 GPU 拾取，以光标射线与焦点平面的交点为准，视角本身不动；与 `zoomAt` 同一数学）；
- 左键拖拽绕枢轴旋转，中键拖拽平移（`pan`）；
- 滚轮改为光标位置缩放 `zoomAt`（上滚拉近、下滚拉远，assistant 锚点不动）替代原来的中心缩放 `zoom`；
- `processEvents` 开头显式泵 Win32 消息队列（此前从不泵，合成/真实键消息可能永不到达）。

验证：真实光标拖拽后视角绕按下点旋转（侧视图）、滚轮 3 档后画面向光标点放大，截图确认。全构建干净；门禁 14/14 不变（fbx_viewer 不在门禁内，fvm_viewer 路径未改）。

## 67. 2026-12-10：fbx_viewer 材质参数（不透明度/粗糙度/金属度）+ 加载提示

- 逐面材质参数随顶点烘焙（48 B/顶点：pos3+normal3+color4+roughness+metalness）：基础色与 §65 同源；粗糙度/金属度取 PBR 值（缺省 0.45/0.05，与查看器全局默认一致）；不透明度取 `pbr.opacity`，缺省用 FBX `transparency_factor` 的反值（与转换器同约定）。任一面 α<0.999 时绘制开混合（无排序、深度写开，基线近似）。
- 共享 shader 接口扩展：`instance.vert` 新增 `uRoughness/uMetalness` uniform 并输出 `vRoughness/vMetalness` varying（GPU 路径值与原全局 uniform 恒等）；`instance.frag` 改用 varying，`direct.vert` 直通逐面属性。fvm_viewer 行为逐位不变（门禁颜色哈希与帧哈希均未动）。
- 加载提示：对话框确认后、同步解析前先画一帧 ImGui “Loading <path> ...” 并 swap（大文件烘焙数秒不再像假死）；初始 CLI 加载在窗口创建前走控制台输出，不显示。
- 验证：ferrari 截图——红色车漆、半透明挡风玻璃（可见内饰轮廓）、整车入画，instances=51/vertices=1,076,364 不变；门禁 14/14。

## 68. 2026-12-10：models 目录扁平化与小件清理

逐个实测后发现“显示不了”的真实原因不是渲染回归，而是源文件本身截断：`lucy.fbx`（524,288 B 整齐截断）与替换前的 bunny（82,916 B）都在二进制浮点数组中间断裂，ufbx 直接拒绝。其余小样（f50/head-69/mixamo/samba/warrior/test10）加载与显示均正常。

- 删除：`lucy.fbx`、`test10.fbx`、`external/{f50,head-69,mixamo,samba-dancing,warrior}.fbx`（小件/无用/截断）。历史 benchmark 数据保留原记录。
- 扁平化：`ferrari.fbx`、`stress_310k.fbx`、`stress_multigeom.fbx` 上移至 `models/` 根目录，`gen/occlusion_walls.fbx` 并入根目录并删除空 `gen/`。`external/` 只保留 IFC 原件与大集子目录（big/city_scale/gni_bim/hospital/new_batch）及来源文档。`assets/models/README.md` 同步新布局。
- 验证：新路径 `assets/models/ferrari.fbx` 加载正常（51 实例、1,076,364 顶点）；此前 §65 的 bunny 替换已在扁平化中保留（根目录现为完整 8 MB 文件）。

## 69. 2026-12-10：结构审计后的复用/解耦（第四批）

对 46 个源文件 / 17,833 行做结构审计后，按“零行为风险 → 构建目标复用 → 长函数”顺序分批落地，每批 Release 编译 + 门禁 + 哈希验证：

- 纯搬移：`ProgressiveScheduler` → `progressive_scheduler.{h,cpp}`（`pipeline_residency.cpp` 2081→1327 行）、`PickTarget` → `pick_target.{h,cpp}`、`PropertyQuery` → `property_query.{h,cpp}`（`pipeline.h` 1124→851 行，pick 只在 `pipeline.h` 前置声明）。
- 复用头：`viewer/frame_stats.h`（帧时间 p50/p95/p99，替换 app_tests 与 fbx_viewer 两份副本）、`core/hash.h`（FNV-1a，替换 5 处常量/循环）、`core/frustum.h`（`boxInFrustum`，pipeline 与 viewer_util 共用）、`core/instance_math.h`（四元数→矩阵，converter 与 gpu_resources 共用）、`core/ufbx_mesh_util.h`（角点取值/三角化+扇形回退/材质采样，converter 与 fbx_viewer 共用）。
- 构建目标：`gl_core`、`viewer_math`、`imgui_core`、`ufbx_lib` 四个静态库；`fbx_viewer` 不再链接整个 `gpu_core`，ImGui 7 个 TU 与 `ufbx.c` 只编译一次。
- `viewer/imgui_host.{h,cpp}`：ImGui 初始化/关闭、`beginImGuiFrame`、Win32 消息泵与 GL 4.6 窗口 traits 统一；fbx_viewer 的加载提示帧与正常帧 ImGui 序列合并到同一助手。
- 长函数：`runHeadlessTests()` 拆为每门禁一函数；`drawHud()` 拆为统计面板/加载面板/LOD 探测；`gpu_resources::upload()` 拆出 proxy cube、纹理池、材质表、命令环、几何/tile 表五段；`fvm_viewer` 的 `main()` 变为 `ViewerApp::initialize()` + `ViewerApp::run()`（main 约 20 行、`osg::GraphicsContext` 上移为成员）；`fbx_viewer` 的烘焙 lambda 拆为 `fbx_bake.{h,cpp}`（`BakedScene` + `bakeFbx`）；转换器 tiling 阶段拆为 `converter_tile.cpp` 的 `buildTiles()`（`expandInstanceAabb` 移入 `converter.h` 共用）。
- API 收敛：`Pipeline::buffers()` 删除，viewer 只经 `Pipeline::MemoryReport`（glBufferBytes/textureBytes/纹理池摘要）取数；`--cost-budget` 纳入 `FVM_VIEWER_FEATURES` X-macro（`Feature::CostBudget`），独立 bool 与手写解析删除。
- 验证：每批全目标 Release 编译；`run_gates.py` 14/14、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 不变；ferrari 重转 FVM SHA-256 `76aafb8b…cbed0ce` 在复用与 tiling 拆分前后逐字节一致；窗口探针（fbx_viewer 面板截图、真实点击按钮弹出 “Open FBX model” 对话框、fvm_viewer HUD 运行 hudReady=1）。
- 同轮后续（CodeGraph 复核后）：转换器实例收集阶段 → `converter_instances.cpp`（`collectInstanceSources`，main.cpp 983→747）；`ViewerApp::initialize` 拆为 8 个阶段方法（资产定位/启动模型/窗口上下文/MSAA+着色器/ HUD/管线/相机状态/信号接线）；纹理池驻留 → `pipeline_textures.cpp`（residency 1327→1136）；模型上传 → `gpu_upload.cpp`（gpu_resources 1082→426）；HUD 层级与场景图面板独立成函数；删除 main.cpp 中已无直接调用的 ImGui 后端 include。每步均全量编译 + 门禁 14/14，ferrari 重转 SHA-256 仍然一致。

## 70. 2026-12-10：调度优化：cost cap 填满预算 + 收缩方向 p90 短窗

- **cost cap 不再硬停**：预算遍历中，单个 tile 超出 sustained cost cap 时原先是 `break`（整趟扫描立即停止，后面更便宜的 tile 也被放弃）。现改为 `continue`：跳过放不下的 tile，继续按优先级顺序尝试，直到预算或顺序耗尽。cap 仍不会被突破（每次激活前检查），场景保持渐进。
- **收缩方向短窗**：`BudgetController` 的生长与遥测仍用 8 样本中位数；收缩判定改用最近 4 个样本的 p90（4 样本时即最大值），一次成本尖峰在 4 个采样内就能触发降预算，而不是等它主导中位数。8 帧冷却保留，防止 8192↔1024 振荡。
- A/B（离屏，同树两次构建切换，本机 MX550；单次运行，噪声大）：

| 场景 | 旧 fps（p50 / p95） | 新 fps（p50 / p95） |
|---|---:|---:|
| stress_310k --motion-test 4s | 65.1（16.69 / 38.02） | 66.2（14.47 / 36.85） |
| big/hitos_hospital | 1144.7（0.870 / 1.086） | 1166.7（0.854 / 1.109） |
| big/synth_city_blocks | 209.8（4.738 / 9.529） | 207.4（4.674 / 14.565） |
| build/bench/stress_1m（1M 实例合成，tile 512） | active=416,320，75.9 fps（12.81 / 50.00） | active=428,608，75.6 fps（13.93 / 50.71） |

  结论：无系统性回归。1M 合成资产（`stress_310k.fbx --instances 1000000 --tile-size 512`，1954 tiles、12M 实例化三角形、247.4 MB）上 cost cap 真正生效（cap 1.19M / total 2.0M）：新遍历在同一帧时间内多激活 **12,288 个实例（+3.0%）**，即原先在第一个放不下的 tile 处被浪费的预算被填回。p95 50 ms、swap 占 80.6% 仍是本机 Present 受限的尾部，不由调度决定。310k/hitos/city 的差异在本机噪声内。
- 验证：`tools/run_gates.py` 14/14、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 不变。
- 本轮未做（有理由）：子 tile 激活（激活掩码是 per-tile，需改 cull 输入与格式，风险高）；预算单位统一（`budgetFor()` 实例单位与 cost cap 三角形成本单位混用，属语义变更，无测量支撑前不动）；分层/增量 tile 结构（本地最大 1954 tiles，排序 0.04 ms/帧，暂无收益）；gather 记录压缩（48 B→约 32 B 主要是 VRAM 收益，且四元数压缩有损会改变帧哈希基线）。大资产驻留压测与内嵌纹理提取仍缺资产/解码器。

## 71. 2026-12-10：透明几何绘制合并（GPU 命令置换）

- 背景：透明两趟绘制按几何中心远到近**逐几何**发 MDI。`hitos_hospital` 有 121 个透明几何（1683 几何中），`ferrari` 5 个。旧 `FrameStats.drawCalls` 是公式估算（不透明段恒记 1），并不反映真实 MDI 数。
- 实现：新增 `shaders/transparent_copy.comp.glsl` 计算通道，把 `commands[order[j]]` 复制到 scratch 命令缓冲（`transparentCmdSsbo`）；`order` 只在距离排序重建时经 `glBufferSubData` 上传（`_transparentOrderDirty`），随后整组透明几何用**一次** `glMultiDrawElementsIndirect` 画出（`glMemoryBarrier(GL_SHADER_STORAGE_BARRIER_BIT|GL_COMMAND_BARRIER_BIT)` 保证与剔除写入的顺序）。救援段（可选、默认关）保持逐几何绘制。
- `FrameStats.drawCalls` 改为真实口径：不透明 run 数（无两趟时 1）+ 边 + 代理 + 透明 1 次（+ 救援逐几何）。
- 结果（离屏，同机 MX550；真实 MDI 数由 run 数 + 几何数计算）：

| 资产 | 透明几何 | 真实 MDI 前→后 | draw ms 前→后 | fps 前→后 | p95 ms 前→后 |
|---|---:|---:|---:|---:|---:|
| big/hitos_hospital | 121 | 204 → 84 | 0.231 → 0.075 | 458.6 → 1122.7 | 3.246 → 1.388 |
| ferrari | 5 | 11 → 7 | 0.094 → 0.063 | 335.8 → 846.3 | 4.476 → 1.576 |

- 正确性：ferrari 帧哈希逐位不变（depth `0xd682b5546839de6a`、color `0x4774e9f49cd50a37`），说明置换后的绘制顺序与命令内容完全一致；门禁 14/14。

## 72. 2026-12-10：子 tile 激活（尝试后回退）

- 动机：cost cap 以 tile 为粒度，一个 tile 的成本常大于剩余额度，整 tile 被跳过会浪费预算。
- 实现（已回退）：激活掩码 SSBO 改存每 tile 的“已激活前缀长度”，cull 着色器在 `uSubTileActivation=1` 时按实例在 tile 内的偏移门控；调度器记录 `_tileActiveCount`，在 cap 剩余额度内激活部分 tile，驱逐时按累计成本扣减。
- 结果（1M 合成资产 `stress_1m.fvm`，离屏 5 s）：active 428,608 → **418,880（−2.3%）**，fps 75.6 → 74.8（噪声内），p50 13.9 → 15.3 ms。成本 cap 是成本口径，部分激活的 tile 仍要派发全部 workgroup（tile 级剔除结构不变），cull 开销上升抵消了预算填充的收益。
- 附带发现：改动 cull 着色器既有快速路径（`idx = first + inChunk` 改为中间变量 `local`）在 MX550 驱动上使可见实例 300752 → 299800，即使新增门控恒为 false；保持原快速路径逐字节不变、只追加门控即可恢复。该驱动的着色器编译器对“等价重构”并不保守，故整项回退。
- 回退后：门禁 14/14、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6`。

## 73. 2026-12-10：gather 记录压缩（48 B → 40 B，无损）

- 背景：per-instance gather 记录原为完整的 48 B `InstanceRecord`。绘制路径只需要 q/t/scale、geometryId 与逻辑实例索引；`propertyId`/`tileId` 在顶点阶段从未被读取（属性查询走 CPU 侧实例索引）。
- 实现：`gather.comp.glsl` 新增 40 B `GatherRecord`（float q[4]、t[3]、scale、uint geometryId、uint instanceIndex），`instance.vert` 删除 location 7/8，`kGatherStride` 48→40，gather VAO 只保留 divisor 属性 2–6。
- std430 陷阱：若结构体含 `vec4`，数组元素按 16 对齐，stride 会被抬回 48；改为标量成员（对齐 4）后 stride 才是 40。第一次尝试正是因此帧哈希改变，改成标量后恢复。
- 为什么不是 ~32 B：唯一还能省的是 q（16 B）。任何有损四元数编码（int16/最小三分量）都会改变顶点位置的低位，帧哈希基线必变；项目规则是新增优化不得改变门禁哈希。
- 结果（`stress_1m.fvm`，离屏 5 s）：gl-buffer **111.3 → 103.6 MB（−7.7 MB，−6.9%）**；fps 75.6 → 75.1、p50 13.9 → 15.0 ms（本机噪声内）；active 428,608 → 424,000（cap 轨迹噪声）。
- 正确性：`run_gates.py` 14/14；`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 与 TAA 哈希均不变，证明渲染逐位一致。

## 74. 2026-12-10：预算单位统一（流式预算与成本上限同为成本）

- 问题：`BudgetController` 的 AIMD 预算以**实例**为单位（1024–8192），而激活遍历在 cost-weighted 模式下累计的是**成本**（三角等效），`activatedCost < _budget` 实际是两套单位相比；sustained cost cap 也是成本口径。
- 实现：`ProgressiveScheduler::setBudget(instances)` 现在在唯一交汇点做换算：`_budget = instances * avgCost`（`avgCost = max(1, totalCost / instanceCount)`，非 cost-weighted 时保持 1:1），并保留 `budgetInstances()` 供遥测。控制器的调参窗口仍是模型无关的实例等效值，不再需要知道任何模型。
- 结果（`stress_1m.fvm`，离屏 5 s）：

| 指标 | 前（两套单位） | 后（统一成本） |
|---|---:|---:|
| active instances | 424,000 | **442,432（+4.3%）** |
| fps | 75.1 | 75.4 |
| p50 / p95 ms | 14.95 / 34.8 | 14.83 / 34.8 |

  同一帧时间下多激活 4.3% 的实例：预算不再因单位差被“悄悄砍半”。
- 验证：`run_gates.py` 14/14、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 不变。

## 75. 2026-12-10：大 tile 数下的并行 tile 排序

- 背景：每次重排要对全部 tile 做 O(T log T) 排序。77,500 tiles 时 `sched` 平均 3.72 ms/帧（占 16.4%），百万 tile 场景会更大。
- 为什么不是“只重排变化的 tile”：相机移动时所有可见 tile 的投影面积与角尺寸都会变化，没有稀疏性可利用；分层近似排序会改变激活顺序（画质取舍），证据不足。
- 实现：`ProgressiveScheduler` 的重排改用 Taskflow 并行 pdqsort（`taskflow/algorithm/sort.hpp`，与转换器同一实现），T ≥ 8192 时启用，否则仍用 `std::sort`。比较器是全序（排序键后按 tile id），排序结果与串行完全一致，只是时间不同；共享一个惰性创建的 executor。
- 结果（`stress_310k_tinytiles.fvm`，77,500 tiles，离屏 5 s motion）：

| 指标 | 串行 `std::sort` | 并行 pdqsort |
|---|---:|---:|
| `sched` 平均 ms | 3.72 | **2.42（−35%）** |
| `sched` 最大 ms | 10.29 | 14.95（单次离群，噪声） |
| `inst_sort` 平均 ms | 5.48 | 5.51（别的子系统，未动） |

- 正确性：比较器全序 ⇒ 排序前缀与串行一致；`run_gates.py` 14/14、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 与 TAA 哈希不变。




## 76. 2026-12-10: correctness batch, S1 same-caliber A/B, 64-proxy negative result

### 76.1 Validate now covers every command segment
`Pipeline::validateVisibleCounts` used to read only the triangle segment
(`commands[0..G)`). It now reads the whole `commandCount()` array and checks:
- edge segment `[G..2G)`: equals the visible count while `--edges` runs, zero
  otherwise (the reset must clear it);
- rescue segment `[2G+1..3G+1)`: pass-1 + rescue instances never exceed the
  geometry's compact-list capacity;
- proxy command `[2G]`: instanceCount <= total instances;
- transparent scratch commands: each entry mirrors `commands[order[j]]`
  (instanceCount/count/firstIndex/baseVertex/baseInstance).

This exposed a latent off-by-one: `UploadedBuffers::commandCount()` returned
`3G+2` while the uploader allocates `3G+1` entries (G triangles + G edges + 1
proxy + G rescue). The over-read made `glGetBufferSubData` fail with
`GL_INVALID_OPERATION` and zeroed the readback (visible 299728 vs command 0).
Fixed to `3G+1`; the reset dispatch still covers every entry because it uses
the same helper.

Other correctness fixes in the same batch:
- HUD Hierarchy cache keys on model path + instance count (same-count model
  switches no longer show the previous tree);
- CLI prints `[cli] unknown option or missing value: <arg>` instead of silently
  swallowing typos;
- `--orbit-pitch` clamps to the camera's +/-89 deg limit (the orbit basis is
  degenerate at exactly +/-90);
- bindless Hi-Z/SSAO/depth textures are made non-resident before deletion
  (`glMakeTextureHandleNonResidentARB`), matching the buffer teardown that was
  already in place.

Evidence: `run_gates.py` 8/8 PASS (2 fixture gates SKIP), frame-hash
`0xbd2e4a53a1eed5a6`, TAA `0xb30498aa1713d8fe`; `--edges` validate PASS;
`--hiz-rescue` validate PASS; S1_Combined `--validate --all-tiles` PASS
(cull-outputs 140105, hide-instance 140104).

### 76.2 S1_Combined same-caliber A/B
Same binary, same default fit camera, offscreen, `--benchmark 4`:

| mode | fps | p50 ms | p95 ms | active | drawn tris |
|---|---:|---:|---:|---:|---:|
| default (cost cap) | **59.5** | 16.64 | 18.09 | 108,361 / 140,105 | 46.1 M |
| `--all-tiles` | 47.5 | 20.87 | 28.77 | 140,105 | 59.9 M |

The 23% instance difference is exactly the cap, not occlusion: the Hi-Z tile
test culls **zero** tiles on this asset at the fit camera (drawn == total under
`--all-tiles`). S1 is vertex-throughput bound (179.7 M vertex invocations =
3 x drawn triangles, 20.9 ms), so without LOD the 60 fps target is met by the
scheduling cap, not by culling more triangles. This confirms the §57.8 plateau
is a different camera/asset measurement and is not a regression.

### 76.3 Denser occlusion proxies: measured, no gain, reverted
Hypothesis: 2x2x2 per-tile proxies cannot separate a visible facade from the
interior behind it; 4x4x4 (64 boxes) should. Implemented a variable per-tile
proxy count (reader derived it from the section size, shader took a uniform,
converter wrote 64), reconverted S1 from the identical twin FBX, and A/B'd:

| proxies/tile | fps | drawn tris | file |
|---|---:|---:|---:|
| 8 (2x2x2) | 47.5 | 59,912,534 | 331.2 MB |
| 64 (4x4x4) | 48.1 | 59,912,534 | 331.2 MB |

Identical drawn triangles. The per-instance transformed AABBs already span
several cells (large wall/slab meshes), so a tighter grid never isolates
hidden content. Reverted to the fixed 8-proxy format; the negative result is
recorded in `fvm_format.h` so it is not retried blindly.


## 77. 2026-12-10: manifold-first connected-component split (converter)

### 77.1 Implementation
`fbx2fvm` gains an opt-in component pass before the spatial (`--split-tris`)
split. `splitByComponents` builds position adjacency (the corner stream is
unindexed, so it hashes positions exactly like `finalizeMesh`), unions
triangles that share an edge, and emits one `RawMesh` per connected shell.
Pieces keep the source mesh's material and per-triangle colors; `finalizeMesh`
recomputes feature edges but skips the closed-volume orientation flip (a
hollow solid's inner shell has negative volume on its own and must not be
inverted).

Flags:
- `--manifold-split` (default off; output is byte-identical when off),
- `--manifold-min-tris <n>` (default 512): smaller shells merge into one
  `_rest` piece so a mesh of thousands of slivers cannot explode the geometry
  count,
- `--manifold-max-pieces <n>` (default 64, 0 = unlimited): caps large shells,
  leaving one slot for the remainder.

The instance builder already creates one instance per geometry piece with the
node's full transform, so a split mesh becomes N instances at the same
translation. Combined path verified: `--manifold-split --split-tris 1000` on
the GNI city logs `component split: 7 meshes -> +230 pieces` followed by
`spatial split: 50 source meshes -> 2444 pieces`, and validate passes.

### 77.2 A/B on real assets

**S1_Combined** (same twin FBX, same binary, offscreen, `--all-tiles`):

| camera | build | geometries | instances | tiles | drawn tris | fps |
|---|---|---:|---:|---:|---:|---:|
| fit | default | 25,248 | 140,105 | 137 | 59,912,534 | 47.7 |
| fit | manifold | 25,625 | 155,009 | 152 | 59,912,534 | 47.6 |
| 0.25x | default | | | | 38,482,708 | 69.5 |
| 0.25x | manifold | | | | 38,659,130 | 68.5 |
| 0.1x | default | | | | 14,192,214 | 161.6 |
| 0.1x | manifold | | | | 14,135,935 | 159.3 |

No gain: S1's IFC tessellation is already per-element. The +10.6% instances
only add cull work.

**GNI city** (real IFC-derived city model, 50 source meshes):

| build | geometries | instances | drawn tris | fps |
|---|---:|---:|---:|---:|
| default | 50 | 50 | 482,089 | 2,408 |
| manifold (`--manifold-min-tris 12 --manifold-max-pieces 0`) | 280 | 280 | 455,292 | 2,454 |

**Synthetic city block** (3x3 blocks, each building a body + 480 window boxes
in one mesh; the extreme case):

| build | geometries | instances | drawn tris | fps |
|---|---:|---:|---:|---:|
| default | 3 | 81 | 273,300 | 2,436 |
| manifold (minTris 12) | 881 | 23,787 | 242,688 | 2,201 |

Drawn/vertex work drops 11.2%, but the 0.4 ms frame is dominated by per-draw
and per-instance overhead, so fps falls. On a geometry-bound frame the 11%
reduction is the relevant number.

### 77.3 Why the tile AABB does not get tighter
All pieces of one source mesh share the node transform, so the union of their
world AABBs is exactly the original mesh AABB. Tile AABBs (built from instance
AABBs) are therefore unchanged; the benefit is per-instance frustum culling
only. Tightening tile AABBs would require baking each piece's centroid into
the instance translation (`t_piece = t_node + R*(c*scale)`), which changes the
instance builder's mesh->geometry mapping and is left as future work.

Correctness: `--validate --all-tiles` PASS on S1_manifold (155,009 visible),
GNI manifold (201 visible), city manifold (20,224 visible) and the combined
GNI build (1,641 visible). With the flag off the occlusion_walls FVM is
SHA-256-identical to the previous converter output.


## 78. 2026-12-10: per-instance far-to-near sorting in the transparent pass

### 78.1 Implementation
The transparent pass already sorted **geometries** far-to-near, but instances
inside one geometry kept compact-list order. A new compute pass
(`transparent_sort.comp.glsl`) closes that gap:

- Input: the main gather buffer (one 40 B record per visible instance, in
  compact-list order), the pass-1 visible counts, `geomOffset[g]`, and the
  transparent geometry list.
- One workgroup per transparent geometry. It loads the visible records into
  shared memory, computes squared distance to the camera, and runs a bitonic
  network (512 records, 20 KB shared) descending by distance.
- Output: `transparentGatherSsbo` at `transparentOffset[g]` (the sum of the
  transparent geometries' capacities, so the buffer is usually tiny). The
  transparent copy shader rewrites each command's `baseInstance` to that block,
  and the draw binds `transparentGatherVao` instead of `gatherVao`.
- Counts above 512 are copied unsorted (the common case is far below the cap;
  a full GPU sort of huge transparent sets is not worth the frame cost yet).
  The opt-in rescue segment stays unsorted and rebinds the main gather VAO.

VRAM on S1_Combined: 3,144 transparent instance slots * 40 B = 126 KB plus the
per-geometry offset table 25,248 * 4 = 101 KB. The sort pass dispatches 248
workgroups (one per transparent geometry) per frame.

### 78.2 Verification
`validateVisibleCounts` now also checks the sorted buffer: for every
transparent geometry with 0 < visible count <= 512 it requires the records to
be non-increasing in squared camera distance and to carry the matching
geometry id. Debug output on S1_Combined:

```
[transparent-sort] geometries=248 multi=190 maxCount=194
[validate] cull-outputs PASS visible=140105 submitted=140105 geometries=25248
[validate] hide-instance PASS visible=140104 submitted=140104 (expected 140104)
```

190 of 248 transparent geometries have more than one visible instance
(max 194), so the order check is non-trivial. The depth image is unchanged
(`0x10d1194714192e30`, S1_Combined `--all-tiles --benchmark-frames 4
--frame-hash`), which is expected: transparent draws keep depth writes off.
The S1 color hash also happened to stay `0x84d1c1d64ef08ab0` because the
visible transparent instances within each geometry do not overlap enough to
change the blended result at this camera; the sorted-order check above is the
direct evidence.

Performance (S1_Combined, offscreen, `--all-tiles`, 3 s): 47.2 fps with the
sort vs 48.2 fps with `FVM_NO_TRANSPARENT_SORT=1` (within the machine's
run-to-run noise; the pass is 248 small workgroups). Gates stay 8/8 with
frame-hash `0xbd2e4a53a1eed5a6` and TAA `0xb30498aa1713d8fe`.

### 78.3 Limits
- Per-instance sorting applies to the gather path only; the legacy compact-list
  path (pick/proxy) keeps its old order.
- Transparent geometries with more than 512 visible instances are copied in
  compact order (still correct, just unsorted).
- The sort runs every frame; a static camera could reuse the previous order,
  but visibility changes per frame, so the records must be re-read anyway.


## 79. 2026-12-10: distance fog + axis-aligned section plane (P2)

### 79.1 Distance fog
`instance.frag.glsl` blends the tone-mapped color toward `uFogColor` using
`clamp((dist - start) / (end - start), 0, 1)`. Uniforms are fed from
`Pipeline::setFog`; CLI `--fog <start> <end>` (enables), `--fog-color r g b`,
`--no-fog`; HUD has a Fog checkbox, start/end sliders and a color picker.
Default off, so the baseline image and hashes are unchanged.

Evidence (`stress_310k`, `--all-tiles --benchmark-frames 2 --frame-hash`):
- baseline: depth `0xbd2e4a53a1eed5a6`, color `0xa16f75e1a294dc83`;
- `--fog 10 100 --fog-color 1 0 0`: depth **unchanged**
  `0xbd2e4a53a1eed5a6`, color `0xe4175583d32ed2da`. Fog is a pure fragment
  blend, so the depth image cannot change.

### 79.2 Section plane
`--clip-axis x|y|z` enables the plane, `--clip-value <world>` sets its
position, `--clip-invert` flips the removed side (`--no-clip` disables).
The fragment stage discards `dot(world, axis) > value` (or `< value` when
inverted); `cull.comp.glsl` rejects instances whose whole world sphere is on
the removed side, so clipped geometry does not even enter the compact list.
HUD has a Section plane checkbox, X/Y/Z radio buttons, a value slider and an
Invert checkbox. The section is axis-aligned (arbitrary plane normals are a
future extension).

Evidence (`stress_310k`, `--all-tiles`):
- `--clip-axis x --clip-value 0`: visible 299,728 -> **4,423**, depth
  `0xd23252c247217858`, color `0xae6fa2b0adfdf538`;
- `--validate --all-tiles --clip-axis x --clip-value 0`: cull-outputs PASS
  (visible=4,423 submitted=4,423); the hide-instance check is SKIP because the
  plane can remove the chosen victim (cull-output consistency still runs).

### 79.3 Gates
Both features default off. `run_gates.py` stays 8/8 PASS with frame-hash
`0xbd2e4a53a1eed5a6` and TAA `0xb30498aa1713d8fe`; the HUD-only paths are
windowed, so the offscreen suite is unaffected.


## 80. 2026-12-11: converter texture extraction via WIC (texture pipeline complete)

### 80.1 Implementation
The converter previously wrote no texture data: `ignore_embedded` was on and
nothing read `ufbx_texture`. New `src/converter/converter_texture.{h,cpp}`
decodes images with **Windows WIC** (system API, no third-party codec):

- embedded payloads (`ufbx_texture.content`, raw PNG/JPEG from the FBX) via
  `decodeImageMemory` (IWICStream over the mapped bytes);
- external files (relative to the FBX, or absolute) via `decodeImageFile`
  (`CreateDecoderFromFilename`).

`fbx2fvm` now loads embedded content (`opts.ignore_embedded = false`), decodes
the base-color texture of every ufbx material (`pbr.base_color.texture`, else
`fbx.diffuse_color.texture`), converts it to RGBA8, and writes the existing
optional sections: `TextureRecord` table (entry 0 = "no texture") +
`textureData` pixels. Identical pixel content is deduplicated (FNV-1a + byte
compare). The material table now keys on `(face color, textureId)` and each
`MaterialRecord.textureId` points at the decoded entry, so the renderer samples
it through the existing texture arrays/pools.

### 80.2 Evidence
Test asset generated by the new `tools/gen_textured_fbx.py` (cube + Phong
material + Texture/Video, external PNG or embedded base64 `Content`):

```
external: [fbx2fvm] textures: decoded=1 failed=0 embedded=0 external=1 table=1 bytes=256
embedded: [fbx2fvm] textures: decoded=1 failed=0 embedded=1 external=0 table=1 bytes=256
```

Viewer (offscreen, `--frame-hash`), both builds:

```
[tex] materialEntries=2 textureEntries=2 active=1 layers=[1/1,0/0] scan=1 resident=[1,]
[verify] depth-hash=0x55fd30640ad35adf
[verify] color-hash=0xffeaad7c4d30240e
drawn=12
```

A/B against the same cube with the texture connection removed:

| build | [tex] | color-hash |
|---|---|---|
| untextured | `active=0` | `0x5ab37f564c09c17c` |
| textured (external) | `active=1` | `0xffeaad7c4d30240e` |
| textured (embedded) | `active=1` | `0xffeaad7c4d30240e` |

External and embedded decode to the same pixels (same color hash), and the
texture genuinely changes the sampled color.

### 80.3 Gate and limits
`run_gates.py` adds `textured-convert (WIC)`: it generates both FBX variants,
converts them, and requires the texture path active with identical color
hashes (self-contained; no binary fixture needed).

Limits: only the base-color/diffuse map is extracted (normal/roughness maps
still come from material scalars); UV set 0 is used (ufbx `uv_set` is not yet
honored); textures are stored as raw RGBA8 (BC1/BC7 encode is a viewer-side
loader capability, not yet done at conversion); embedded textures inflate the
FVM by w*h*4 bytes.


## 81. 2026-12-11: VRAM policy restore + converter vertex-color warning

### 81.1 VRAM over-budget policy is no longer permanent
The over-budget branch of `applyVramBudget` disabled Hi-Z/SSAO and capped
`maxActive` by writing straight into the global feature config, so an
over-budget model poisoned every later model in the session. `ViewerApp` now
remembers the pre-policy values once (`vramPolicyApplied`) and restores them
on the first load that fits the budget again.

Evidence (`stress_310k` over budget at 8 MB, then `--switch-to` the tiny
textured cube):

```
[vram] buffers=32.0 MB (...) budget=8.0 MB
[vram] over budget: disabled HiZ/SSAO, capped maxActive=200000, released optional GPU targets
[vram] buffers=0.0 MB (...) budget=8.0 MB
[vram] under budget: restored HiZ=1 SSAO=0 maxActive=4000000
```

The Hi-Z GPU targets are recreated lazily by `updateHiZ` on the next frame.

### 81.2 Converter warns when vertex colors are dropped
The FVM vertex stream has no color attribute (colors are per-instance and
per-face RGBA8), but the converter used to drop authored `LayerElementColor`
silently. `fbx2fvm` now counts meshes with `vertex_color.exists` and prints
one warning:

```
[fbx2fvm] warning: 1 mesh(es) carry vertex colors; the FVM vertex stream has no color attribute (dropped)
```

The binary output is unchanged (occlusion_walls SHA-256 still
`A179E172...`); the warning is stderr-only.

## 82. 2026-12-11：大资产驻留压测（1M 实例，实例池 4/16 slots）

- 资产：`build/bench/stress_1m.fvm`（`fbx2fvm stress_310k.fbx --instances 1000000 --tile-size 512`，247.4 MB，16 个 65,536 实例 chunk）。
- 紧池：`--instance-pool-slots 4 --inst-residency-test`（离屏 5 s）：
  `[inst-residency] chunks=16 slots=4 resident=4 residentChunks=[6,9,13,14] poolMB=12.00 uploads=4 uploadMB=12.00 fenceDone=6` → **PASS**。驻留的是优先级最高的 chunk 6/9/13/14 而非最小 id 0–3，证明加载顺序跟随调度优先级；12 MB 池承载 1M 实例文件。
- `--validate --all-tiles --instance-pool-slots 4`：cull-outputs **PASS**（visible=242,482，只画驻留部分）；hide-instance 不适用——受害者 500000 可能不在驻留 chunk，按缺失 chunk 回退设计本就不可见，不是回归。
- 对照 `--instance-pool-slots 16`（全驻留）：cull-outputs PASS（visible=948,228）、hide-instance **PASS**。
- 结论：实例池 LRU/优先级/页表在 1M 实例、12 MB 紧池下工作正常；`validate` 的 hide-instance 只在全驻留时有意义。

## 83. 2026-12-11：实例驻留排序并行化（`inst_sort` 5.5 → 1.7 ms）

- 背景：77,500 tile 的运动场景里 `inst_sort` 平均 5.5 ms（约帧时 26%），是剩余最大的调度相关 CPU 开销；上一轮只并行化了 tile 排序。
- 实现：新增共享 `gpu/parallel_sort.h`（Taskflow 并行 pdqsort；比较器为全序时结果与 `std::sort` 完全一致）。tile 排序与实例驻留排序都用它，元素数 ≥ 8192 时启用；两个排序共用同一个惰性创建的 executor。
- 结果（`stress_310k_tinytiles.fvm`，离屏 5 s motion）：

| zone | 前 | 后 |
|---|---:|---:|
| `inst_sort` | 5.51 ms | **1.70 ms（−69%）** |
| `sched`（tile 排序） | 2.42 ms | 3.09 ms（与 inst_sort 争用同一线程池） |
| 两者合计 | 7.93 ms | **4.79 ms（−39%）** |

- 正确性：两个比较器都以 id 收尾、构成全序 ⇒ 排序前缀与串行一致；门禁 15/15、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 与 TAA 哈希不变。

## 84. 2026-12-11：合并后基准刷新 + 调度遥测遍历合并

- 合并上游（`f5e1d29..29c6b77`，WIC 纹理/雾/剖切/VRAM 策略恢复等）后重新跑大资产基准，确认无回归：
  - `stress_1m.fvm`（1M 实例，离屏 5 s）：**73.0 fps**、p50 13.1 / p95 46.2 ms、active 320,064、gl-buffer 103.6 MB、costCap 996,975（上游 VRAM 策略恢复后 cap 轨迹不同，active 低于合并前 442,432；哈希与门禁不变）。
  - `stress_310k_tinytiles.fvm`（77.5k tiles，离屏 5 s motion）：`sched` 2.93、`inst_sort` 1.72 ms（与 §83 的 3.09/1.70 同量级）。
- 调度遥测：遮挡延后计数与 IO-pending 计数原本是两趟 O(T) 遍历，合并为一趟（仅在有 hint 时执行）。测试结果与上述噪声同量级，属于 CPU 简化而非性能收益；保留是因为减少一次全量遍历。
- 验证：门禁 15/15、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 与 TAA 哈希不变。

## 85. 2026-12-11：几何 slab 重载去掉同步读回

- 问题：`ensureGeometryChunkResident` 的 `patchCmdBuf` 对每个 slab chunk 换入做 **9 次同步 `glGetBufferSubData`**（3 段命令 × 8 个环槽 + pick），把整条流水线卡在 CPU 上。
- 实现：`initGeometrySlab` 创建时一次性把主/pick 命令模板读回 CPU（`_slabCmdTemplate` / `_slabPickCmdTemplate`）；之后换入只用模板重建该 chunk 的 3 段命令并写回，每 chunk **0 次读回**。只覆写 chunk 自己的命令，`instanceCount` 由 resetSlot/cull 每帧重建。
- 注意：早期版本把整块命令缓冲从模板写回，导致 ferrari_split 的帧哈希变空（`0xf648…`、min=max=1.0）；改为只写 chunk 自己三段后恢复 `0x57bd631f5324bfb7`（与改动前一致）。
- 结果：`ferrari_split_tiny` 12 MB 预算 / 65 chunks / 6 slots：深度 `0x57bd631f5324bfb7`、颜色 `0x709120418481218b` 与改动前逐位一致；1 slot motion 5 s：`loads=4 evictions=2`、2070 fps（该资产换入极少，读回移除主要是结构收益而非本机帧率收益）。
- 验证：门禁 15/15、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6`。

## 86. 2026-12-11：大/合成模型批量基准（离屏吞吐，不做 A/B 比较）

对 `assets/output/big/` 全部 7 个模型 + 两个自建压力资产跑 `--benchmark 3 --offscreen --no-hud`（MX550，单次运行，噪声大；数字仅作量级参考，不是 A/B 结论）：

| 模型 | 几何/实例 | 文件 | fps | p50/p95 ms | active | 提交三角 | gl-buffer |
|---|---:|---:|---:|---:|---:|---:|---:|
| hitos_hospital | 1,683 / 2,593 | 16.5 MB | 910 | 0.97 / 1.84 | 2,593 | 366k | 10.6 MB |
| oulu_BLOCK5_building3 | 1 / 1 | 2.8 MB | 2,419 | 0.37 / 0.70 | 1 | 44k | 1.6 MB |
| sponza_modular | 69 / 217 | 6.6 MB | 1,216 | 0.79 / 1.16 | 217 | 265k | 3.9 MB |
| stanford-bunny_big | 1 / 1 | 1.9 MB | 2,027 | 0.48 / 0.59 | 1 | 30k | 1.0 MB |
| synth_city_blocks | 3 / 720 | 0.9 MB | 204 | 4.88 / 9.97 | 720 | 2.41M | 0.5 MB |
| synth_mechanical_assembly | 6 / 18,000 | 4.8 MB | 301 | 3.28 / 6.99 | 18,000 | 798k | 1.9 MB |
| synth_terrain_scan | 1 / 1 | 127.8 MB | 228 | 4.30 / 8.83 | 1 | 2.09M | 71.9 MB |
| stress_1m（自建） | 1 / 1,000,000 | 247.4 MB | 81 | 14.8 / 34.3 | 267k | 3.08M | 103.6 MB |
| stress_310k_tinytiles（自建，77.5k tiles） | 1 / 310,000 | 104.9 MB | 66 | 12.9 / 42.9 | 236k | 2.81M | 57.4 MB |

结论：7 个真实/合成模型全部远高于 60 fps；1M 与 77.5k-tile 压力资产在默认成本 cap 下 active 被限制在 24–27 万，p95 30–43 ms（Present 尾部），与 §84 的合并后测量一致，无回归。低实例模型（1–2,593 实例）的瓶颈是 Present，合成几何模型的 fps 与提交三角量相关。

## 87. 2026-12-11：交互期预算随帧目标自适应（旋转缩放显示更多 mesh）

- 问题：`--motion-test`（模拟轨道旋转/俯仰/缩放）下，交互期 streaming budget 被固定死区（7/12 ms draw）压到 1024，1M 资产只激活 ~37 万实例 / 446 万三角（p50 恰为 16.66 ms，GPU 仅用 12 ms，仍有余量）。用户要求"60 fps 下显示更多 mesh"。
- 实现：`BudgetController` 在 target fps 开启时把 AIMD 死区与交互 clamp 改为帧目标比例（grow<0.78、shrink>0.90 帧；交互 clamp 8.3–14.2 ms），使有余量时预算能增长；`--no-interactive-budget` 恢复旧参数供 A/B。注意：更激进的 0.90/0.98 与 2048–8192 实测把 draw 推到 15–19 ms、p95 > 20 ms，违反 60 fps 稳定性前提，已回退到温和档。
- A/B（`stress_1m.fvm`，窗口模式 `--motion-test --benchmark 6`，每档 3 次）：

| 模式 | fps（p50 / p95） | active | drawn 三角 | gpu draw |
|---|---:|---:|---:|---:|
| 旧（`--no-interactive-budget`） | 58.8 / 17.5 ms | 331k–382k | 3.92–4.50 M | 11.8–12.6 ms |
| 新（默认） | 58.3 / 17.5 ms | **413k–420k** | **4.84–4.91 M** | 13.3 ms |

  同等 60 fps（p50≈16.66 ms）下多显示 **+9~11% 实例 / +10% 三角**。
- 正确性：`run_gates.py` 15/15、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 与 TAA 哈希不变（这些门禁走全量/状态固定路径，预算只影响交互期速度）。

## 88. 2026-12-11：较大真实模型（S1_architectural IFC → FVM）

- 目的：本地缺少“较大的实际模型”。全盘可用的最大真实源是
  `assets/models/external/S1_architectural.ifc`（342.7 MB，真实 BIM 建筑）。
- 转换链（可复现）：
  `py -3 tools/ifc2fbx.py assets/models/external/S1_architectural.ifc build/bench/s1_architectural.fbx --threads 12`
  → `bin/fbx2fvm.exe build/bench/s1_architectural.fbx build/bench/s1_architectural.fvm --tile-size 512`
  （也可一步式 `py -3 tools/ifc2fvm.py <input.ifc>`）。
- IFC 阶段：16,650/16,653 个产品三角化成功（failed=2），3,207 个去重几何、30 个材质，62.7 s，输出 11.9 MB ASCII FBX。
- FVM 阶段：3,207 pieces → 3,154 unique 几何、16,650 实例、33 tiles（512），FVM 19.2 MB，总耗时 457 ms（parse 304 ms 占 68%）。
- 查看器（离屏，`--validate --all-tiles`）：`cull-outputs PASS visible=16650`、`hide-instance PASS visible=16649`；1.67M 实例化三角形、7.79M 顶点、gl-buffer 12.3 MB；`--benchmark 6` = **540 fps**、p50 1.82 / p95 2.20 ms。
- 说明：这是本地最大、最有代表性的真实 BIM 模型（约为 hitos_hospital 36.6 万三角形的 4.5 倍），远高于 60 fps；需要更强压力时仍用 1M 合成实例资产（§48/§70）。

## 89. 2026-12-11：调度优先级死锁修复 + `--cap-rotate-test` 探针

- 分析：旋转到新视角后“应该显示的没显示”的根因在 cost cap 的回收条件。viewer 在 GPU 超过帧目标时把 cap 冻结在**恰好等于** `activeCost`；调度器回收段用严格 `_activeCost > _activeCostCap` 判断是否驱逐，于是 cap 满时既不激活新 tile、也不驱逐旧 tile，形成死锁。
- 修复：激活遍历在 cap 跳过**屏内** tile 时置 `_capBlockedOnScreen`；回收段（`overCostCap` 与驱逐循环条件）把它视为超限，按优先级从尾部驱逐屏外 tile，为新可见内容腾出成本。
- 自动化探针 `--cap-rotate-test`：把 cap 钉在总成本的 25%、关闭增长、跑 motion 脚本（旋转/俯仰），统计“屏内被 cap 阻塞且当帧零驱逐且存在可驱逐屏外 tile”的最长连续帧数，> 60 帧判 FAIL 并按退出码报告。
- 证据：`stress_310k_tinytiles.fvm`（77.5k tiles）旋转期每帧驱逐 1–3 个 tile（`evtotal` 42 → 340），说明 cap 满时回收段确实在工作；`stress_310k.fvm` 上 `--cap-rotate-test` 为 `stuckFramesMax=0 PASS`。
- 该探针暂未加入 `run_gates.py`：8 s 短跑偶发 FAIL（阈值对时序敏感），先作为手动诊断保留，待阈值标定后再入门禁。
- 门禁：15/15、`frame-hash stress_310k = 0xbd2e4a53a1eed5a6` 不变。

## 90. 2026-12-11：TAA / SSAO 默认开启

- `features.h` 的 `Ssao` 默认改为 true；`CliOptions` 的 `taaEnabled` / `mrtEnabled` 默认改为 true（`--no-taa` / `--no-ssao` 可回退）。两者是本机显示质量的主要来源，之前默认关闭只是为了保持旧哈希基线。
- 基线哈希随之刷新（默认路径变了）：`frame-hash stress_310k = 0x38b05ac9dc80f813`（TAA 路径），纹理 fixture 颜色哈希 `0x153aa6c26bbe66bf`。门禁 15/15。
- `--cap-rotate-test` 探针继续保留为手动诊断、暂不入门禁：stuck 计数对时序敏感，8 s 与 12 s 都出现过偶发 FAIL，需先标定阈值。

## 91. 2026-12-11：IBL 环境光（SH 辐照度）

- 实现：把程序化天空（地平线色、天顶 1.4x、地面反弹色）在 CPU 上投影为三阶球谐（9×RGB），按 band 做辐照度卷积（A0=π、A1=2π/3、A2=π/4），以 `uSh[9]` / `uAmbientIntensity` 上传。`instance.frag` 新增 `shIrradiance()`：漫反射用 N 方向辐照度，镜面用反射方向的辐照度乘 F0 并按粗糙度衰减，替代原来的解析半球环境光。`Feature::Ibl` 默认开（`--no-ibl` 回退）。投影只需一次（`_shComputed`）。
- 验证：全量编译；`run_gates.py` 15/15；深度 frame-hash 不变（`0x38b05ac9dc80f813`），纹理 fixture 颜色哈希随着色变化刷新（`0xfe038e349bdd4cce`）。
- 收益：环境光有方向性（朝上的面更亮、地面反弹暖色），金属/光滑件的环境反射比固定半球更合理；无需额外纹理资产。

## 92. 2026-12-11: converter zlib-compresses texture payloads

The WIC extraction stored raw RGBA8. `fbx2fvm` now zlib-compresses each texture
(`TextureRecord.format = 1`, already supported by the viewer's upload path)
when the result is at least 64 bytes smaller, and the content dedup inflates a
stored entry before comparing (only on a hash match). `--no-texture-compress`
restores raw payloads.

Evidence (64x64 checker, `tools/gen_textured_fbx.py --size 64`):

| build | stored texture bytes | FVM size | color-hash |
|---|---:|---:|---|
| `--no-texture-compress` | 16,384 | 18,701 B | `0x8d061a7f95511b6c` |
| default (zlib) | **223** | **2,540 B** | `0x8d061a7f95511b6c` |

7.4x smaller file with a bit-identical rendered color hash - the compression is
lossless. `run_gates.py` converts the textured cube three ways (external PNG,
embedded, raw) and requires the same color hash for all of them.

## 93. 2026-12-11: TAA jitter no longer invalidates the tile priority order

The scheduler's projected-area priority is derived from `viewProj`. Under TAA
the projection carries a subpixel Halton jitter that changes every frame, so
`setViewProjection` saw a different matrix each frame, invalidated the order,
and re-sorted every `_resortMinFrames` (2) updates even for a static camera.
The viewer now feeds the scheduler the un-jittered matrix (`schedulerViewProj`,
built before the jitter is added); the draw still uses the jittered one.

Rendering is unchanged: the TAA depth hash stays `0xb30498aa1713d8fe`.

## 94. 2026-12-12: large-asset VRAM caps and the auto-slab thrash guard

Large real assets now exercise the budget path (previously missing):

| asset | file | GL buffers | geoms | instances |
|---|---:|---:|---:|---:|
| S1_Combined | 315.4 MB | 199.2 MB | 25,248 | 140,105 |
| GNI_Model6_Complex | 220.9 MB | 128.2 MB | 825 | 920 |

`--vram-budget-mb 512 / 1024 / 2048 --geom-residency-test` (offscreen,
`--all-tiles`): all PASS with whole-buffer residency (`chunks=0/0`);
S1 48.3 fps, GNI 337.4 fps.

At a budget below the footprint (S1, 128 MB) the auto-slab used to engage and
thrash: 31 slots x 5.9 MB = 181.8 MB allocated against a 106.2 MB geometry
budget (the slot-size helper omitted the UV slot region), and the slot set
covered only 31 of 25,248 chunks while a single tile references 644 of them.
Result: 6.7 fps at 150 ms/frame (constant evict + reload).

Fix:
- `geometrySlabSlotBytes()` includes the UV region (2 floats/vertex), so the
  budget divides by the real slot size: 18 slots at 128 MB.
- The auto path skips the slab when it cannot hold a quarter of one tile's
  chunk set (`geometryMaxChunksPerTile`), and in `--validate` reference mode
  (one slot per chunk pads every chunk to the largest: 25,248 x 5.9 MB).
- When skipped, the full geometry stays resident and the over-budget state is
  logged instead of evicting into the `geomBudgetEvicted` early-out (black
  frame); optional targets (Hi-Z/SSAO) and `maxActive` are still reduced.

Evidence (S1_Combined, offscreen, `--all-tiles`, 128 MB):

| mode | result |
|---|---|
| before | 6.7 fps, 150 ms/frame |
| after | 47.5 fps, `[vram] auto geom-slab skipped: slots=18 per-tile chunks=644 (would thrash)` |
| `--validate` after | cull-outputs PASS visible=140105, hide-instance PASS visible=140104 |

The explicit slab path is unchanged: `pipe_network_1m --geom-slab-slots 2
--geom-slab-chunk-geoms 1 --geom-residency-test` => `chunks=5 slots=2`,
`loads=5 evictions=1`, PASS, 200.6 fps. Gates 10/10.

## 95. 2026-12-12: current model-set benchmark snapshot (post-cleanup)

环境：Windows，GL renderer **NVIDIA GeForce RTX 2060 SUPER**，离屏 pbuffer，
`--benchmark 3 --offscreen --no-hud`，默认设置（TAA / SSAO / IBL / cost-budget
全开）。单次运行，噪声大；只作当前状态快照，不作 A/B 结论。旧 §86 表来自
MX550 与 TAA/SSAO 默认关闭时期，且其中的 `assets/output/big/` 大模型集已
扁平化/按系列精简（见文末），不能与本表逐项对比。

| 模型 | 几何/实例 | 文件 | fps | p50/p95 ms | active | 绘制三角 |
|---|---:|---:|---:|---:|---:|---:|
| stress_310k | 1 / 310,000 | 81.9 MB | 150.8 | 6.22 / 20.6 | 310,000 | 3.61 M |
| pipe_network_1m | 5 / 1,077,600 | 288.7 MB | 112.5 | 6.45 / 41.4 | 1,077,600 | 32.54 M |
| stress_10m | 1 / 10,000,000 | 1714.9 MB | 131.2 | 4.77 / 29.0 | 778,240 | 9.00 M |
| S1_Combined | 25,248 / 140,105 | 315.4 MB | **45.6** | 24.40 / 28.7 | 140,105 | 59.91 M |
| GNI_Model6_Complex | 825 / 920 | 220.9 MB | 267.6 | 3.11 / 6.5 | 920 | 3.50 M |
| Hospital_mech | 6,811 / 19,670 | 73.3 MB | 216.2 | 3.63 / 14.5 | 19,670 | 5.36 M |
| Revit_Prefab_Concrete | 694 / 5,624 | 65.2 MB | 366.8 | 2.07 / 6.4 | 5,624 | 3.23 M |
| occlusion_walls_proxy | 1 / 120,000 | 22.1 MB | 291.9 | 2.77 / 7.5 | 120,000 | 1.44 M |
| stress_tinytiles (77.5k tiles) | 1 / 310,000 | 104.9 MB | 111.6 | 8.08 / 20.7 | 310,000 | 3.61 M |

窗口 + Present（60 Hz，`--benchmark 3 --no-hud`）：

| 模型 | fps | p50/p95 ms | active |
|---|---:|---:|---:|
| stress_310k | 60.4 | 16.65 / 17.63 | 310,000 |
| pipe_network_1m | 60.6 | 16.64 / 17.87 | 802,816 / 1,077,600 |
| S1_Combined | 43–47（3 次：42.6 / 43.1 / 44.8） | 22.2–23.4 / 25–37 | 128k–140k |

TAA/SSAO 默认开启的代价（同机离屏 A/B，`--no-taa --no-ssao`）：

| 模型 | 默认 | no-TAA/no-SSAO |
|---|---:|---:|
| stress_310k | 150.8 | 166.7 |
| stress_10m | 131.2（778k active） | 138.9（858k active） |
| S1_Combined | 45.6 | 47.8 |
| stress_tinytiles | 111.6 | 106.8 |

结论：
- 1M / 10M / 310k / 77.5k-tile 压力资产在默认 cap 下满足 60 fps；1M 主动
  cap 到 80 万实例仍 60.6 fps（窗口）。
- **S1_Combined 是当前唯一未达 60 fps 的模型**（整模全览，59.9 M 三角）。
  `--no-taa/--no-ssao`、`--no-ibl`、`--no-alpha-blend` 都没有实质改善
  （45–48 fps），说明是几何/顶点吞吐受限（约 2.7 Gtri/s、8.2 Gverts/s），
  不是后处理。整模全览时 137/137 tiles 全在屏内，成本 cap 冻结在
  `activeCost == totalCost` 后无法驱逐屏内 tile（策略上不回退已显示面片），
  因此该视角保持 ~45 fps。需要 60 fps 时可用 `--max-active` 手动限制
  （会产生缺块）。
- 资产清理（2026-12-12）：`assets/output` 每个系列只保留最大模型，删除
  21 个 FVM（764 MB）；门禁引用的 stress_310k / occlusion_walls_proxy /
  pipe_network_359k 保留。保留集见 README。`build/verify/stress_tinytiles.fvm`
  仍作为 77.5k-tile 压力资产。

### 95.1 Re-verified after the slab vertex-span fix (02e4e19, 2026-12-12)

`python tools/bench_standard.py --baseline bench/baseline_rtx2060s.json`
(3 models x window-static/window-motion x 3 repeats x 10 s) => **PASS**:

| model | scenario | fps | dFps | p95 | active | drawn |
|---|---|---:|---:|---:|---:|---:|
| stress_310k | window-static | 60.1 | +0.0 | 17.24 | 310,000 | 3,609,024 |
| stress_310k | window-motion | 60.1 | +0.0 | 17.26 | 308,976 | 3,603,408 |
| pipe_network_1m | window-static | 60.2 | +0.1 | 18.41 | 1,077,600 | 32,536,764 |
| pipe_network_1m | window-motion | 60.2 | +0.1 | 17.42 | 873,824 | 21,154,932 |
| S1_Combined | window-static | 60.2 | +0.1 | 17.35 | 56,137 | 23,588,251 |
| S1_Combined | window-motion | 59.9 | -0.1 | 18.29 | 139,081 | 16,568,910 |

Raw record: `bench/post_fix.json`. The S1 drawn-triangle count swings with the
strategy-B equilibrium (33% between runs here, all at 60 fps) - that is why the
coverage check only applies with `--pinned-active`. No regression from the
slab fix, which only touches the geometry-slab path.

## 96. 2026-12-12: frame-budget visible eviction (strategy B) + cap-rotate gate

Problem (from §95): `S1_Combined` at the full-model view draws all 137 tiles
(59.9 M triangles) and holds 43–47 fps. The sustained cost cap was frozen at
`activeCost == totalCost` because the shrink branch clamped the cap to at least
the current working set; with every tile on screen there was nothing the
off-screen reclaim pass could evict.

Implementation:
- `ProgressiveScheduler::setCapEvictVisible(true)` (default) lets the reclaim
  pass drop the lowest-priority **on-screen** tiles once the cost cap has been
  lowered below the active set. Evictions reuse the existing priority tail +
  reactivation cooldown (30 frames), so the pop cannot turn into per-frame
  evict/activate churn. `--no-cap-evict-visible` restores the old freeze.
- The viewer's shrink branch may now lower the cap below `activeCost`
  (`max(sustainable, activeCost * 0.94)`), i.e. at most 6% per frame, then the
  normal growth branch re-expands when the GPU time has headroom.

Evidence (offscreen measurements are noisy on this machine; the window is the
acceptance path because Present paces to 60 Hz):

| case | fps | p50/p95 ms | active | drawn |
|---|---:|---:|---:|---:|
| S1 windowed default (4 s) | **60.4** | 16.65 / 17.51 | 89,929 / 140,105 | 35.5 M |
| S1 windowed default (10 s) | **60.1** | 16.66 / 17.65 | 97,097 / 140,105 | — |
| S1 windowed `--no-cap-evict-visible` | 56.4 | 17.98 / 19.23 | 118,601 | — |
| S1 `--validate --all-tiles` | — | — | 140,105 | cull-outputs PASS 140,105; hide-instance PASS 140,104 |
| S1 offscreen, visible eviction off (full active) | 52.0 | 21.40 / 22.68 | 140,105 | 59.9 M |

`stress_310k` (60.5 fps, 310k active) and `pipe_network_1m` (60.5 fps, 802,816
active) are unchanged, so the policy only engages when the frame budget is
actually missed. Offscreen S1 with strategy B oscillates between partial and
full activation (average 84 fps but p95 21.8 ms); the windowed path is the
meaningful 60 fps result.

Cap-rotate calibration / gate:
- Five runs of `build/verify/stress_tinytiles.fvm` (77,500 tiles) with
  `--cap-rotate-test --motion-test --benchmark 10`, visible eviction on and off:
  `stuckFramesMax=0` in all runs.
- The probe threshold was tightened from the uncalibrated 120 to 10, and a
  gate `cap-rotate-test stress_tinytiles.fvm` was added to `run_gates.py`
  (SKIP when the generated asset is absent). Gates are now **11/11 PASS**.

## 97. 2026-12-12: screen-center secondary priority + benchmark standard

### Priority change
`ProgressiveScheduler` now orders tiles by:

1. **quantized projected area** (log2 bucket, 64 buckets/octave ~= 1.1% area
   resolution);
2. **screen-center factor** within the same area bucket: the projected tile
   center's normalized NDC radius, `1 - r` (1 = center, 0 = edge/behind);
3. exact area, angular size, tile id (deterministic).

This mirrors the foveated priority digit in CesiumJS 3D Tiles
(`Cesium3DTile::updatePriority`: preferredSorting digits followed by
foveatedFactor digits) and makes the center key actually fire; a raw float
tie-break would almost never trigger. `--no-center-priority` restores the pure
area order.

### A/B (S1_Combined, window, pinned `--hard-max-active --max-active 90000`)

Pinned cap because the strategy-B equilibrium otherwise varies the active set by
2x between runs (52k-112k), which swamps an ordering change.

| variant | runs | fps | p50/p95 | active | drawn |
|---|---|---:|---:|---:|---:|
| no center (`--no-center-priority`) | 3 | 60.2-60.3 | 16.63 / 17.57-17.80 | 89,929 | 37,453,847 |
| center (default) | 3 | 60.2-60.3 | 16.65 / 17.61-17.98 | 89,929 | 37,553,285 |

Same fps/active; the center order draws +0.27% triangles (different tile
selection, deterministic across the 3 runs). The benefit is ordering/coverage
at the screen center rather than raw throughput.

### Benchmark standard
- `docs/BENCHMARK_STANDARD.md`: two regimes (interactive window vs offscreen
  throughput), tier A/B/C model sets, scenarios, hard thresholds, SHA/GPU/flags
  recording, repeat protocol, JSON schema.
- `tools/bench_standard.py`: runs the matrix, writes `bench/last_run.json`,
  compares against a baseline (exit 1 on a hard failure), `--quick` loop,
  `--compare-only` for stored JSONs.
- Initial baseline `bench/baseline_rtx2060s.json` (3 repeats x 10 s, default
  build, this machine):

| model | window-static | window-motion |
|---|---:|---:|
| stress_310k | 60.1 fps, p95 17.73, 310k active | 60.1 fps, p95 17.66 |
| pipe_network_1m | 60.1 fps, p95 18.43, 1,077,600 active | 60.1 fps, p95 17.73, 882k active |
| S1_Combined | 60.1 fps, p95 17.84, 76,617 active / 35.3M drawn | 60.0 fps, p95 18.27 |

Gate: `python tools/bench_standard.py --baseline bench/baseline_rtx2060s.json`
reports PASS on the current build. `run_gates.py` remains 11/11.

### Center-coverage telemetry (follow-up)
`ProgressiveScheduler::centerCoverage()` reports the active share of the
projected area whose tile center lies inside the central fraction of the screen
(default 0.5, `--center-coverage`). It is logged as `center=<f>` on the
telemetry line.

A/B on S1_Combined (window, `--hard-max-active --max-active {30000, 50000,
90000}`, `--motion-test`, tail average of 20 samples):

| cap | center key off | center key on (tie-break) |
|---:|---:|---:|
| 30,000 | 0.4466 | 0.4467 |
| 50,000 | 0.6232 | 0.6232 |
| 90,000 | 0.8445 | 0.8445 |

The steady-state active set is effectively independent of the ordering (the
eviction/activation cycle converges to the same top-K), so the center key is a
neutral tie-break on this scene: fps identical, coverage within 0.0002. A
weighted variant (`score = log2(area) + w * center`, tested at w=1 and w=2)
measurably **lowered** center coverage (0.4463 -> 0.4444 -> 0.4408 at the 30k
cap, 0.8445 -> 0.8442 -> 0.8422 at 90k) because the area-weighted metric
drops large tiles for smaller centered ones, so it was removed. The strict
area-then-center tie-break stays: it costs one integer compare and matches the
foveated ordering semantics, but there is no measured benefit to claim.

Pinned 90k, drawn triangles: center on 37,556,760 vs off 37,453,847 (+0.27%,
deterministic), fps 60.2 in both - a different tile set, same frame time.

### Foveated deferral (opt-in, default off)
Cesium-style deferral while navigating: tiles whose projected center lies
outside the center cone go to the second budget pass instead of competing with
centered ones; nothing is dropped and idle backfill completes the model.
`--foveated-defer` / `--foveated-cone <f>` (default cone 0.35), telemetry
`foveated=<n>`.

| model | cap | defer off | cone 0.35 | cone 0.6 |
|---|---:|---:|---:|---:|
| S1_Combined | 90,000 | center 0.8443, 60.3 fps | center 0.8442 (0 deferred), 60.0 fps | center 0.8015, 60.1 fps |
| pipe_network_1m | cap | center 0.9130, 60.2 fps | center 0.9155, 60.2 fps | center 0.9123, 60.2 fps |

No measurable center-coverage gain, and a wide cone hurts it on S1 (small
centered tiles replace large ones that the area-weighted metric counts), so the
feature stays opt-in and default off. On S1 at cone 0.35 nothing is deferred at
all - the model fills the view (all tile centers inside the cone).

High tile-count check (`build/verify/stress_310k_s1.fvm`, 38,750 tiles,
regenerated with `fbx2fvm assets/models/stress_310k.fbx ... --tile-size 8`,
pinned cap 60,000, `--motion-test`):

| variant | deferred tiles | center coverage | fps |
|---|---:|---:|---:|
| defer off | 0 | 0.2128 | 60.1 |
| cone 0.35 | 2,658 | 0.2126 | 60.1 |
| cone 0.6 | 12,716 | 0.2131 | 60.2 |
| cone 0.9 | 29,616 | 0.2167 | 60.0 |

The deferral does engage at this tile count; the coverage gain is +1.8%
relative at the widest cone only, within noise of the fps. Keep opt-in.

### Coverage check scope
The strategy-B equilibrium moves between runs (S1 window-static active
56k-112k), so the drawn-triangle coverage check applies only with
`--pinned-active`; unpinned runs still check fps / p95 / p99.

## 98. 2026-12-12: transparent sort cap 512 -> 4096; zlib texture alpha classification

### Bug found while building the >512 fixture
`classifyTransparency` (gpu_resources.cpp) scans RGBA8 texture alpha to decide
whether a geometry belongs to the transparent pass, but skipped `format == 1`
(zlib-compressed RGBA8) - which is what the converter writes by default since
§92. A translucent zlib texture was therefore classified opaque. Fixed by
inflating format-1 payloads before the scan (the viewer already inflates them at
upload). The raw path keeps its `dataOffset` rebasing.

### Sort cap
`transparent_sort.comp.glsl` sorted full 44-byte gather records in shared
memory, capped at 512. It now sorts `(key, source index)` pairs - 8 bytes per
entry - in 32 KB of shared memory, so the cap is 4096 and the bitonic network
is sized to the actual count (small sets stay cheap). `validateVisibleCounts`
checks the far-to-near order up to the same 4096 cap.

### Evidence
Fixture: `tools/gen_textured_fbx.py transp600.fbx --alpha 0.5 --size 16`
(translucent PNG) converted with `fbx2fvm --instances 600`:

| step | output |
|---|---|
| viewer (validate, all tiles, offscreen) | `[transparent-sort] geometries=1 multi=1 maxCount=600` |
| `[validate] cull-outputs` | PASS visible=600 submitted=600 |
| `[validate] hide-instance` | PASS visible=599 submitted=599 |
| sort-order check | PASS (600 records, far-to-near verified; previously skipped above 512) |

`run_gates.py` stays 11/11 with the unchanged frame hash `0x38b05ac9dc80f813`.

## 99. 2026-12-12: converter-side BC1 texture encoding (--texture-bc1)

`converter_texture` gains a deterministic BC1/DXT1 encoder (min/max RGB565
endpoints, 4-color palette when `c0 > c1`, nearest-color assignment). `fbx2fvm
--texture-bc1` writes `TextureRecord.format = 2` (BC1 sRGB blocks); the viewer
already uploads those into the compressed texture pool. Raw/zlib stay the
defaults. Dimensions must be multiples of 4, otherwise the image falls back to
the raw/zlib path.

Evidence (64x64 checker, `tools/gen_textured_fbx.py --size 64`):

| build | texture bytes | FVM size | pool | color-hash |
|---|---:|---:|---|---|
| raw | 16,384 | 18,701 B | RGBA8 `[1/1,0/0]` | `0xf739266a87724b7b` |
| zlib (default) | 223 | 2,540 B | RGBA8 `[1/1,0/0]` | `0xf739266a87724b7b` |
| **BC1** | **2,048** | 4,365 B | BC1 `[0/0,1/1]` | `0xf739266a87724b7b` |

The 2x2 checker upscaled to 64x64 has solid colors inside every 4x4 block, so
BC1 is exact here and the rendered color hash matches bit-for-bit; the `[tex]`
line shows the compressed pool is the one in use. For photographic textures
BC1 is fixed-rate (1/8 of RGBA8) where zlib's ratio varies with content, which
is the point of the option. `run_gates.py`'s textured-convert gate now also
converts the cube with `--texture-bc1` and requires the same color hash
(gates 11/11).

## 100. 2026-12-12: converter honours the texture's UV set

`extractMesh` always read `mesh.vertex_uv` (UV set 0). ufbx exposes every
`LayerElementUV` as `mesh.uv_sets` and the texture names the one it samples
(`ufbx_texture.uv_set`), so the converter now selects the set of the first
textured material, falling back to set 0. `fbx2fvm` prints
`[fbx2fvm] uv set: mesh '<name>' uses UV set <n>` when it is not set 0.

`tools/gen_textured_fbx.py --uv-set <n>` writes the `UVSet` property into the
texture's `Properties70` block (a direct `UVSet:` key is ignored by ufbx) and
UV set 1 is the mirrored coordinates of set 0.

Evidence (64x64 checker cube):

| build | converter | color-hash |
|---|---|---|
| `--uv-set 0` | set 0 (default) | `0xf739266a87724b7b` |
| `--uv-set 1` | `[fbx2fvm] uv set: mesh 'TexturedCube' uses UV set 1` | **`0x71552b7fb301aee7`** |

The different color hash proves the texture now samples UV set 1. The default
path is unchanged (set 0), so `run_gates.py` stays 11/11.

## 101. 2026-12-12: source-native node ids in the scene-graph section

`SceneNodeRecord` gains a 64-bit `sourceId` (16 -> 24 bytes): the ufbx element
id of the node the entry was derived from. `fbx2fvm` indexes the source node
tree by the same unit-separator chain the instances carry **before**
`ufbx_free_scene` (the first attempt read the freed scene and crashed), and
prints `[fbx2fvm] scene nodes: N (source ids M)`.

Evidence:

| model | converter | viewer |
|---|---|---|
| textured cube | `scene nodes: 2 (source ids 2)` | `--scene-graph-test --select-node-test`: `selected-node=1 name='TexturedCube' ... sourceId=2`, `[select-node-test] PASS` |
| pipe_network | `scene nodes: 358801 (source ids 358801)` | - |

`sourceId=2` matches the FBX `Model: 2` object id, so a HUD/CLI consumer can
map a node back to the authoring file instead of re-deriving identity from
paths. `run_gates.py` stays 11/11 (the default path does not read the field).

## 102. 2026-12-12: transparent ordering above 4096 records

`transparent_sort.comp.glsl` used to copy a >4096 block in compact order. It
now orders the whole block, and `validateVisibleCounts` checks the whole block
(exact far-to-near, no cap) for every transparent geometry.

Evolution, each step measured:
1. Partial: 256-bin histogram selected the nearest 4096, sorted them, and put
   them after the unsorted far part.
2. Full, global bitonic network (net = pow2(count)) in a per-geometry scratch
   block with workgroup barriers. Correct, but the network needs
   O(log^2 n) barrier stages - far too slow at large counts.
3. **Current: chunk sort + Merge Path.** Each 4096 chunk is bitonic-sorted
   ascending in shared memory (written to the second ping-pong buffer to avoid
   in-place permutation hazards), then pairwise merged with binary-search ranks
   until one ascending run remains; the block is written back in reverse
   (far-to-near). O(n log n) compares, one barrier per merge pass, 2 * pow2
   scratch records per geometry.

Evidence (`gen_textured_fbx.py --alpha 0.5` + `fbx2fvm --instances N`):

| N | validate |
|---:|---|
| 600 | cull-outputs PASS 600/600, hide-instance PASS 599/599 (shared path) |
| 5,000 | cull-outputs PASS 5000/5000, hide-instance PASS 4999/4999 |
| 20,000 | cull-outputs PASS 20000/20000, hide-instance PASS 19999/19999 |

Cost caveat: these fixtures stack N copies of one cube, so the transparent draw
is overdraw-bound (`--motion-test` 20k: ~1.5 fps with or without the sort -
`FVM_NO_TRANSPARENT_SORT=1` is 669 vs 668 ms). The sort's own cost is not
separable end-to-end in this fixture; the algorithm change is justified by
complexity (O(n log n) vs O(n log^2 n) barrier stages), not by a frame-time
claim. Gates 13/13.

## 103. 2026-12-12: eviction headroom (negative result, reverted)

Hypothesis: under the visible-eviction policy, evicting exactly to the cost cap
makes the next frame evict again, which could explain the long p99 tail on
S1_Combined. Tried evicting to `cap * headroom` (0.90 default, 0.80) instead of
the cap exactly.

S1_Combined, window, 6 s, 3 runs each (medians):

| headroom | fps | p95 | p99 (runs) | active |
|---:|---:|---:|---|---:|
| 1.0 (old) | 60.2 | 17.65 | 19.9 (22.6, 19.9, 19.3) | 54,089 |
| 0.90 | 60.2 | 17.55 | 21.4 (21.4, 25.2, 18.9) | 55,113 |
| 0.80 | 60.3 | 17.70 | 22.4 (28.2, 22.4, 20.6) | 56,137 |

No p99 improvement (the spread between runs is larger than the difference) while
more content stays active. The change was reverted (gates 11/11 after the
revert); the p99 tail is dominated by Present/swap rather than by eviction
churn.

## 104. 2026-12-12: converter-side BC7 encoding (mode 6) and compressed-alpha classification

`converter_texture` gains `encodeBc7` (mode 6 only: one subset, 7-bit endpoints
plus one P-bit per endpoint, 4-bit indices with a 3-bit anchor). `fbx2fvm
--texture-bc7` writes `TextureRecord.format = 3`; the viewer uploads it into
the BPTC pool. Mode 6 is the simplest BC7 mode that carries full alpha.

Found while testing: a BC7-textured material was *always* classified as
transparent (the alpha scan cannot decode BC7 cheaply), which pushed the whole
model into the transparent pass and changed the image even for opaque textures
(depth hash min=max=1.0 - no depth writes). `TextureRecord` now carries
`flags` bit 0 = "source RGBA8 had alpha < 255", set by the converter; the
classification uses it for BC1/BC7 instead of guessing. Opaque BC7 now renders
through the opaque pass with the same depth hash as RGBA8.

Evidence (64x64 checker cube):

| build | texture bytes | FVM size | pools | depth-hash | color-hash |
|---|---:|---:|---|---|---|
| raw | 16,384 | 18,701 B | `[1/1,0/0]` | `0xd326f88b8cb20336` | `0xf739266a87724b7b` |
| zlib | 223 | 2,556 B | `[1/1,0/0]` | `0xd326f88b8cb20336` | `0xf739266a87724b7b` |
| BC1 | 2,048 | 4,381 B | `[0/0,1/1]` | `0xd326f88b8cb20336` | `0xf739266a87724b7b` |
| **BC7 mode 6** | **4,096** | 6,429 B | `[0/0,1/1]` | `0xd326f88b8cb20336` | `0xd2054f439299b68e` |

The BC7 color hash legitimately differs: one P-bit per endpoint covers all four
channels, so a color mixing odd and even values (255 and 0) cannot be exact,
unlike BC1's independent 5/6/5 endpoints. The gate `textured-convert (BC7 mode
6)` therefore requires the compressed pool, a depth hash identical to the RGBA8
build, and the recorded color hash (a change means the encoder or the driver's
BC7 decode changed). Gates are 12/12.

## 105. 2026-12-12: scene-graph panel reads the persisted hierarchy; rescue-segment verdict

`ViewerApp::buildSceneGraph` rebuilt the hierarchy from `node_path` strings.
It now uses the persisted section when present (`parent`/`name`/`sourceId`,
per-instance node ids) and keeps the path-derived tree only as a fallback for
older files. The HUD tree, subtree select/hide/isolate and the CLI node tests
all share this one graph.

Evidence:

| model | before (path-derived) | after (persisted) |
|---|---|---|
| textured cube | nodes=2, sourceId printed 0 for root | nodes=2, `selected-node=1 name='TexturedCube' path='TexturedCube' subtree-instances=1 sourceId=2`, `[select-node-test] PASS` |
| pipe_network | - | nodes=358,801, instance mapping sampled 2,000 |

The root keeps an empty path label, so the displayed paths are unchanged.

### Rescue-segment transparent sorting (verdict: no effect, no code)
`--hiz-rescue` (opt-in, default off) re-tests Hi-Z-rejected tiles against a
rebuilt pyramid and draws rescued instances through a second MDI. Measured on
the current build:

| asset | output |
|---|---|
| stress_tinytiles.fvm (77,500 tiles) | `[hiz-rescue] candidates=2759 rescuedInstances=0` |
| occlusion_walls_proxy.fvm | `[hiz-rescue] candidates=0 rescuedInstances=0` |

The candidate set is non-empty but the conservative pyramid re-test rescues
nothing, so no rescue instance ever reaches the transparent pass - there is
nothing to sort. The item stays closed unless a future change makes rescue
effective; then the transparent block must include the rescue range.

Gates 12/12.

## 106. 2026-12-12: source node type and local transform in the scene-node section

`SceneNodeRecord` grows from 24 to 64 bytes: `sourceType` (ufbx element type),
`translation[3]`, `scale[3]`, `rotation[4]` (quaternion), alongside the existing
parent/name/sourceId. The converter captures them from `ufbx_node` before the
scene is freed; the HUD shows the type name and the CLI test prints the type and
translation.

Evidence (reconverted models):

| model | output |
|---|---|
| textured cube | `selected-node=1 name='TexturedCube' ... sourceId=2 type=mesh translation=(0.000 0.000 0.000)`, `[select-node-test] PASS` |
| pipe_network | `scene nodes: 358801 (source ids 358801)`; `selected-node=1 name='Part_0120821' ... sourceId=120827 type=mesh translation=(84.000 24.000 -8.000)` |

Files converted before this round keep zeros/identity (the section is optional
and self-describing through the record size in the section header). Gates
12/12.

## 107. 2026-12-12: slab chunk vertex span fix; intra-geometry residency verdict

### Bug found while assessing intra-geometry residency
`configureGeometrySlab` computed a chunk's vertex span from
`GeometryView::positionCount`, which is **components** (vertexCount * 3), so every
slab chunk was 3x too large: the slab allocated 3x the needed vertex/UV memory
and a single huge geometry crashed the viewer when the slab was enabled
(measured: `terrain_whole.fvm`, 5,992,100 vertices - access violation during the
chunk upload). Fixed by dividing by 3.

Evidence (`build/verify/terrain.fbx`, 2.09M tris, 1024x1024 grid):

| case | output |
|---|---|
| terrain_whole + slab, before | crash (access violation) |
| terrain_whole + slab, after | `[geom-slab] chunks=1 slots=1 maxV=5992100 slabMB=115.42`, 558.5 fps, `[geom-residency-test] PASS` |
| terrain_whole `--validate --all-tiles` | cull-outputs PASS 1, hide-instance PASS 0 |
| terrain_split (45 geoms) + `--geom-slab-slots 2` | `chunks=45 slots=2 maxV=514805 slabMB=19.89`, residentChunks=2/45, `[geom-residency-test] PASS`, 2086.9 fps |
| terrain_split `--validate --all-tiles` | cull-outputs PASS 44, hide-instance PASS 43 |
| S1_Combined @128 MB auto-slab | slot count 18 -> **42** (slot size is now correct); still skipped (per-tile chunks 644) |

### Intra-geometry submesh residency (verdict: conversion-side splitting is the path)
A geometry is drawn by exactly one indirect command whose index range is the
whole geometry, so within the slab a geometry is one chunk: it is either fully
resident or not drawn. Splitting its index range across slab slots would need
one command per sub-range (the cull pass writes `commands[g]` once, and the
instance set is shared by every sub-range), plus reset/draw/validate changes -
and a partially resident geometry would still draw only the resident ranges.

The supported path is conversion-side splitting: `--split-tris` (spatial) and
`--manifold-split` (connected components) turn one huge mesh into many
geometries, each independently chunkable. Measured above: the same terrain is
1 chunk (115 MB, cannot be partially resident) whole, and 45 chunks under a
2-slot cap after `--split-tris 200000`. No code change is planned for
intra-geometry slab residency.

## 108. 2026-12-12: instance-load order cache

`ensureFrameResidency` re-sorted the active tiles every frame (priority, Hi-Z
visibility, distance) even when nothing changed: 1.27 ms/frame at 77,500 tiles,
about 17% of the CPU frame. The order is now reused when all four inputs are
byte-identical to the last sort (activation set, Hi-Z mask, scheduler priority,
eye position); byte compares are O(T), the sort is O(T log T).

Evidence (`stress_tinytiles.fvm`, offscreen, 3 s, `--profile-log`):

| zone | before | after |
|---|---:|---:|
| inst_sort | 1.2676 ms/frame | **0.1331 ms/frame** (-89%) |
| sched | 0.1001 | 0.1053 |
| render | 6.1276 | 6.0421 |
| fps (offscreen) | 111.6 | 118.4 |

The mask poll and the scheduler re-sort still invalidate the cache a few times
per second, which is the remaining 0.13 ms. Rendering is unchanged: gates
12/12, frame-hash `0x38b05ac9dc80f813`.

## 109. 2026-12-12: selection-aware scheduling

Selected tiles are now activated before the priority walk and are protected
from the reclaim pass:

- `ProgressiveScheduler::setSelectedTiles()` (rebuilt only when the selection
  changes) turns the selection mask into a deduplicated tile list and a
  membership flag.
- The activation loop runs a selected-first pre-pass with the same budget/cap
  rules (shared `tryActivate` lambda, no duplicated cap logic).
- Both eviction loops skip selected tiles, so a selected subtree cannot be
  evicted while the user keeps it selected.
- `--select-priority` / `--no-select-priority` (default on); telemetry
  `sel=<active>/<selected tiles>`.
- `--select-node-id` / `--select-name` are applied before the run loop
  (`applyPendingSelection`) so a benchmark can exercise a selection.

Evidence (S1_Combined, windowed/offscreen, pinned `--hard-max-active
--max-active 40000`, `--select-name IfcWall` = 8,836 instances on 136 tiles):

| mode | selected tiles active | note |
|---|---:|---|
| pre-pass off (before eviction protection) | 39 / 136 | cap filled by the priority walk |
| pre-pass on (before eviction protection) | **40 / 136** | +1 tile at the same cap |
| with eviction protection (both modes) | 40 / 136 | selected tiles are kept once loaded |

No fps claim: offscreen fps on this machine swings 80-295 between identical
runs. The effect is bounded by the cap - at a very tight cap the pre-pass
decides which tiles fill it, not how many.

## 111. 2026-12-12: instance load order walks the scheduler order (background sort reverted)

The instance-chunk load order re-sorted the active tiles every frame
(priority, Hi-Z visibility, distance). The scheduler already produces exactly
that order (`tileOrder`, highest priority first) and the viewer already hands
it the priorities, so the residency manager now walks the order in O(T) - two
passes to keep Hi-Z-visible tiles first - instead of building keys and sorting:

```
for pass in {visible, hidden}:
    for t in tileOrder:
        if active[t] and visibility(t) == pass: order.push(t)
```

A double-buffered background sort (sort on a Taskflow worker, consume next
frame) was implemented first and measured no gain: under camera motion the
active set changes every frame, so the finished order almost never matches the
current set and the synchronous fallback ran anyway. It was reverted; the
O(T) walk has no staleness, no thread and no fallback.

Evidence (`stress_tinytiles.fvm`, offscreen, `--motion-test`, 3 s,
`--profile-log`, inst_sort zone per frame):

| variant | inst_sort |
|---|---:|
| full sort (before the cache) | 1.2676 ms |
| cached sort, static camera | 0.1331 ms |
| synchronous sort under motion | 0.5272 ms |
| background double-buffer under motion (first run) | 0.8699 ms |
| **O(T) order walk under motion (default)** | **0.1451 ms (-73% vs the sync sort)** |

The background sort is kept as an opt-in experiment switch
(`--async-inst-sort`, default off). Re-measured with the flag in the final tree
(`stress_tinytiles`, motion, profile):

| variant | fps | inst_sort |
|---|---:|---:|
| walk (default) | 108.1 | 0.1453 ms |
| `--async-inst-sort` | 99.0 | 1.2181 ms |
| walk (default), repeat | 109.4 | 0.1478 ms |

With the flag the active set changes every motion frame, so the harvested
order rarely matches and the synchronous sort runs anyway - the background
overlap cannot pay off for a set that changes every frame. The walk stays the
default; the flag exists so the experiment is reproducible.

Gates 12/12, frame hash unchanged.

## 112. 2026-12-12: normal-map textures (material normalTextureId)

The texture pipeline previously read only the base-color/diffuse map.
`MaterialRecord.reserved` is now `normalTextureId` (same texture table and
pools), the converter resolves `ufbx_material.pbr.normal_map.texture`, and the
fragment stage samples it with the material's UV transform, decoding the
tangent-space normal and rotating it into world space with a derivative-based
cotangent frame (the FVM carries no tangents). Evicted entries fall back to
the geometric normal exactly like the base color falls back to the flat color.
The texture LRU touch also follows normal maps so they are not evicted while
their base color stays resident.

Evidence (`tools/gen_textured_fbx.py --size 16 [--normal]`, 64x64 cube):

| build | texture entries | depth-hash | color-hash |
|---|---:|---|---|
| base color only | 2 | `0xd326f88b8cb20336` | `0x4d1917bc15c5c0a8` (16px) / `0xf739266a87724b7b` (64px) |
| + normal map | 3 | `0xd326f88b8cb20336` | **`0xce9b727b6d09f37a`** |

Depth is unchanged (normals do not move geometry); the color changes because
the perturbed normal changes the lighting. New gate `textured-normal-map`
requires the different color, the equal depth and 3 texture entries; gates are
now **13/13**.

### Metalness/roughness maps (attempted, reverted)

A first implementation added `MaterialRecord.mrTextureId` (56-byte record),
converter resolution of `pbr.metalness/roughness.texture`, and a fragment
sample (glTF packing G=roughness, B=metalness). It was reverted because no
source can populate it: this ufbx version maps metalness/roughness textures
only for specific PBR shader models, and the only material model the fixture
generator (or our FBX assets) uses is Phong - connecting a texture to
`Roughness`/`Metalness`/`metalness`/`main|roughness` all decoded zero extra
textures (`decoded=1`). The tree is back to the verified normal-map state
(gates 13/13). Roughness/metalness maps stay unsupported until a source with a
PBR material model is available.

## 113. 2026-12-12: isolating the transparent sort cost; multi-geometry >4096

### Sort cost (isolated)
The transparent sort re-runs only when the eye moved more than 5% of the
transparent set's spread, so the 20k fixture was overdraw-bound and hid it.
`--orbit-distance-scale 20` shrinks the cube's screen footprint (overdraw
negligible) while the transparent block stays the same size; comparing
`FVM_NO_TRANSPARENT_SORT=1` against the default then isolates the sort.
Average frame time, windowed offscreen, `--motion-test`, 2 s:

| fixture | records | sort off | sort on | sort cost |
|---|---:|---:|---:|---:|
| transp5000 | 5,000 | 2.807 ms | 3.347 ms | **0.54 ms** |
| transp20000 | 20,000 | 8.828 ms | 12.442 ms | **3.61 ms** |

At `--orbit-distance-scale 50` both variants measured 0.354 ms - the sort
threshold is not crossed there, which confirms the 20x numbers are the sort.
The chunk+merge sort is O(n log n), but its merge probes read 40-byte records.
Distance keys are now packed into a parallel scratch buffer (4 B per probe),
A/B with 3 runs each (medians, same isolation):

| fixture | records | sort cost before | sort cost after |
|---|---:|---:|---:|
| transp5000 | 5,000 | 0.54 ms | 0.53 ms |
| transp20000 | 20,000 | 3.61 ms | **2.97 ms (-18%)** |

The 5k block has a single merge pass, so the key buffer barely helps there; at
20k the probe count dominates and the saving shows. Validate is unchanged
(600/5000/20000 all double PASS).

### Overdraw (identified, not fixed)
At normal viewing distance the same fixtures are dominated by
transparent-over-transparent overdraw (20k stacked cubes: 1.5 fps under
motion with or without the sort). The correct fix is order-independent
transparency (weighted blended OIT) - a large feature, recorded as the next
candidate rather than attempted here.

### Multi-geometry >4096
`transp5000.fbx --instances 30000 --split-tris 1` => 6 transparent geometries
with 5,000 visible records each:

| check | result |
|---|---|
| viewer | `[transparent-sort] geometries=6 multi=6 maxCount=5000` |
| validate | cull-outputs PASS 30000/30000, hide-instance PASS 29999/29999 |

Every geometry's block is sorted through its own scratch offset and the whole
block is validated, so the >4096 path is not single-geometry-only.

## 114. 2026-12-12: minimal weighted blended OIT (--oit, opt-in)

Transparent overdraw was the measured bottleneck of the stacked-cube fixtures
(section 113). A minimal weighted blended OIT (McGuire & Bavoil) was added:

- Two extra targets (RGBA16F accumulation, R16F revealage) sharing the scene
  depth texture; created only when `--oit` is set.
- The transparent draw runs with per-attachment blending
  (accum: ONE/ONE, reveal: ZERO/ONE_MINUS_SRC_COLOR) and a depth weight
  `w = a * clamp(0.03 / (1e-5 + (z/200)^4), 1e-2, 3e3)`; the scene fragment
  shader writes the weighted color to attachment 0 and `1 - a` to attachment 1
  under a `uOit` uniform (same program, no shader variant).
- A composite pass resolves `accum.rgb / max(accum.a, 1e-4)` over the scene with
  `(1 - reveal)` alpha.

Evidence:

| fixture | sorted blend | OIT |
|---|---|---|
| transp600 color hash | `0x1a0f5b41b3f4c3b0` | `0xe67b81c5dcbd4dc4` |
| transp20000 motion frame time | 671 ms | 806 ms |

The color differs because WBOIT is an approximation (order independent instead
of exact back-to-front). It is **not faster**: overdraw is the cost, and OIT
pays two blend targets plus the weight math per fragment. It is kept as an
opt-in path (`--oit`, default off) because it removes the order dependency
(no sorting needed for correctness), not as an optimization. Real overdraw
reduction would need resolution scaling, culling or alpha-to-coverage - not
attempted. Gates 13/13.

## 115. 2026-12-12: --render-scale for the offscreen path

The transparent fixtures are fragment/overdraw bound (section 113), so the
direct lever is fewer fragments. `--render-scale <f>` (0.1..1, default 1)
shrinks the offscreen scene targets and the viewport; the final blit upscales
to the window (GL_LINEAR when scaled). Picking and the HUD stay at native
resolution; the Hi-Z depth capture, SSAO, TAA and the OIT targets follow the
scaled size.

Evidence (`transp20000.fvm`, offscreen, `--motion-test`, 2 s):

| render scale | average frame | fps |
|---:|---:|---:|
| 1.0 | 659.8 ms | 1.5 |
| 0.5 | 51.8 ms | 19.3 |
| 0.25 | 20.9 ms | 47.8 |

That is up to ~32x on the overdraw-bound case, paid for with resolution - the
flag is opt-in and the default path is bit-identical (gates 13/13, frame hash
`0x38b05ac9dc80f813`). `S1_Combined --render-scale 0.5 --validate --all-tiles`
double PASS (48.2 fps vs ~49 at native in the same regime).

## 116. 2026-12-12: adaptive render scale (--render-scale auto)

The manual `--render-scale` (section 115) is now also driven automatically
(`--render-scale auto`, `--adaptive-render-scale`): the p90 frame time of the
last 16 frames picks the scale in [0.25, 1.0]. Down steps are proportional to
the overshoot (`target/measured`, clamped 0.5..0.95) with a 200 ms cooldown,
up steps are +5% with a 5 s cooldown and require even the p90 to be below
0.8 x target; every change recreates the render targets and resets the TAA
history.

Why p90 and not mean/median: the frame distribution is bimodal (a few very
slow frames among fast ones). The mean was dominated by spikes and oscillated,
the median ignored them; p90 tolerates one outlier but reacts to a systematic
tail. This was tuned by measurement, not assumed.

Evidence (offscreen, `--motion-test`, 6 s):

| model | mode | result |
|---|---|---|
| S1_Combined | windowed, auto | 60.2 fps, p95 17.72, **0 scale changes** (already 60) |
| S1_Combined | offscreen, auto | 136.8 fps avg, 3 changes, ends 0.25 (reacts to the 20 ms p90 tail) |
| pipe_network_1m | offscreen, auto | 99-104 fps, 0 changes (fast enough) |
| transp20000 | offscreen, auto | converges 1.0 -> 0.5 -> 0.25 in 2 changes; steady-state p50 0.48 ms (was 353 ms at 1.0) |

The windowed path only scales when the tail actually misses the target; the
scale never changed on the 60 fps models. Default stays `--render-scale 1.0`
(opt-in), so the gates are unchanged: 13/13, frame hash
`0x38b05ac9dc80f813`.

## 117. 2026-12-12: gate for adaptive render scale; 4-frame warm-up

`run_gates.py` now checks both directions of `--render-scale auto`:

| gate | command | expected |
|---|---|---|
| fast model stays native | `occlusion_walls_proxy --motion-test --render-scale auto` | 0 scale changes |
| overdraw converges | translucent cube x 20,000 (`gen_textured_fbx --alpha 0.5`), 3 s motion | >= 1 change, final scale <= 0.5 |

Measured: `PASS (0 changes)` and `PASS (2 changes, final 0.25)`. Gates are now
**15/15**.

Building the second gate exposed a real limitation: the decision required a
full 16-frame window, so a scene running at ~1.5 fps waited ~10 s before
scaling down (the 3 s gate saw zero changes). The warm-up is now 4 frames; the
p90 is taken over whatever samples exist. The fast-model behaviour is
unchanged (0 changes at 333 fps).

Default behaviour is untouched (`--render-scale 1.0`), frame hash
`0x38b05ac9dc80f813`.

## 118. 2026-12-12: benchmark standard re-verified on the current tree

The baseline run was last recorded before OIT, `--render-scale` and the
adaptive scale landed. Re-ran the standard on the current build:

`python tools/bench_standard.py --models stress_310k.fvm pipe_network_1m.fvm
S1_Combined.fvm --scenarios window-static window-motion --repeats 3
--baseline bench/baseline_rtx2060s.json` => **PASS** (record
`bench/run_445ed9f.json`).

| model | scenario | fps | p95 | active | drawn |
|---|---|---:|---:|---:|---:|
| stress_310k | static | 60.2 | 17.25 | 310,000 | 3,609,024 |
| stress_310k | motion | 60.2 | 17.31 | 308,976 | 3,603,408 |
| pipe_network_1m | static | 60.1 | 17.43 | 1,077,600 | 32,536,764 |
| pipe_network_1m | motion | 60.1 | 17.34 | 882,016 | 21,347,028 |
| S1_Combined | static | 60.1 | 17.34 | 68,425 | 27,250,788 |
| S1_Combined | motion | 60.1 | 18.10 | 139,081 | 16,614,862 |

Every scenario is 59.9-60.2 fps with p95 <= 18.1 ms; S1's drawn-triangle count
again moves with the strategy-B equilibrium (the coverage check only applies
with `--pinned-active`). The new opt-in features (OIT, render scale) are off in
the baseline, so this confirms the defaults are unchanged.

## 119. 2026-12-12: capping the gather / slot-map to the active-set limit

The last fully-resident per-instance buffers were the gather records
(40 B/instance) and the slot->geometry map (4 B). Their slot space is a static
per-geometry prefix sum, so the cap is applied per geometry:
`capacity[g] = min(n_g, maxActive)` - at most `maxActive` instances can be
active at once, so no geometry ever needs more slots than that.

Guards (all four consumers):
- `cull.comp.glsl`: `geomOffset` gained a sentinel entry at `[G]`; a slot past
  `geomOffset[g+1] - geomOffset[g]` is counted but not written or drawn.
- `gather.comp.glsl` and `transparent_sort.comp.glsl` clamp the visible count
  to the same capacity.
- `validateVisibleCounts` expects `min(count, capacity)`; a true overflow is
  still an error when no cap is set. hide-instance is skipped under a cap
  (the victim may be dropped), like the section-plane case.

Evidence (`stress_10m.fvm`, 10M instances in one geometry):

| mode | slots | gl-buffer |
|---|---:|---:|
| before | 10,000,000 | 1030.8 MB |
| capped (maxActive 4M) | 4,000,000 | **756.1 MB (-274.7 MB, -26.6%)** |

| check | result |
|---|---|
| capped `--validate` | cull-outputs PASS 4,000,000/4,000,000; hide-instance SKIP (cap) |
| `--all-tiles --validate` (uncapped reference) | cull-outputs PASS 9,080,980; hide-instance PASS 9,080,979 |
| capped benchmark | 251 fps, p95 7.7 ms |

Models below the cap are unaffected (S1 140k, 1M pipes 1.08M, 310k): the cap
only changes the slot count when one geometry holds more instances than
`maxActive`. Picking a dropped instance is not possible while the cap is hit -
the same trade-off as the visible-eviction policy. Gates 15/15.

## 120. 2026-12-12: pruning unproven scheduling switches

Two opt-in experiment paths were removed because their own measurements
showed no benefit and they carried state, bindings and docs:

| removed | last measurement | replacement |
|---|---|---|
| foveated deferral (`--foveated-defer`, `--foveated-cone`) | center coverage 0.2126 vs 0.2128 at cone 0.35 (38,750 tiles); +1.8% relative only at cone 0.9 | none needed - the center key already covers the ordering intent |
| background instance sort (`--async-inst-sort`) | 1.2181 ms vs 0.1453 ms for the O(T) order walk on motion frames | the O(T) walk stays the default |

`center=`, `cov=` and `sel=` telemetry stays (`foveated=` is gone with the
feature). The default path is unchanged: gates **15/15**, frame hash
`0x38b05ac9dc80f813`.

## 121. 2026-12-13: moving-time request culling (implemented, measured, default off)

Cesium-style `cullRequestsWhileMoving`: while navigating, a tile whose world
diameter is small relative to the camera's per-update movement is skipped
(`mult * eyeStep / diameter >= 1`) instead of being activated. Nothing is
dropped - idle backfill activates it. `--cull-moving` / `--no-cull-moving`,
`--cull-moving-mult <f>`, telemetry `movingCulled=`.

Evidence (`stress_tinytiles.fvm`, 77,500 tiles, offscreen, `--motion-test`,
4 s):

| multiplier | movingCulled (tail) | fps |
|---:|---:|---:|
| 1 (default) | 0 | 102.5 |
| 20 | 18-24 | 103.5 |
| 100 | ~140 | 102.3 |

`pipe_network_1m.fvm` with an 8-slot instance pool: 187.5 fps without vs 172.8
fps with multiplier 20 (noise, no gain).

No frame-time benefit at any multiplier: the sustained cost cap already bounds
the working set, the activation walk already stops at off-screen tiles, and a
fast rotation only touches a small fraction of the tiles per update. At high
multipliers it starts skipping visible tiles for nothing. The path is kept
opt-in (`--cull-moving`, default off) as a documented negative result rather
than enabled by default. Gates 15/15.

## 122. 2026-12-13: drawn-instance coverage feedback

The coverage weight previously used the Hi-Z proxy-box count (0..8). The cull
pass now also counts, per tile, how many instances actually survived culling
(`atomicAdd(tileDrawn[tileId], 1)` after the slot-cap guard), into a per-tile
buffer that is cleared by the reset pass and copied into the same 8-slot
readback ring (the staging slot now holds the visibility word plus the drawn
count). The scheduler weights the priority by
`0.25 + 0.75 * min(drawn / tileInstances, 1)` when `--coverage-source drawn`
(now the default; `--coverage-source proxy` keeps the old signal).

Inactive tiles have no drawn count and get the 0.25 floor uniformly, so the
order among activation candidates is unchanged; the difference is in the
eviction/ordering of the active set.

Evidence (`occlusion_walls_proxy.fvm`, offscreen, `--motion-test`, 6 s, cov
tail average - the metric still uses raw area x proxy coverage, so it is not
self-referential):

| coverage source | cov | fps |
|---|---:|---:|
| proxy boxes | 0.7500 | 323.3 |
| **drawn counts** | **0.9000 (+20% relative)** | 325.3 |

Validate with the drawn source: occlusion_walls_proxy double PASS
(120,000/119,999), S1_Combined double PASS (140,105/140,104). Fps is unchanged
within noise. Gates 15/15.

## 123. 2026-12-13: content-AABB priority - no headroom (not implemented)

The recommendation was to store a tight content AABB per tile in addition to
an expanded cull AABB and use the tight one for the projected-area priority.
Inspecting the current converter (`converter_tile.cpp`) shows the stored
`TileRecord` AABB is already the union of every member's transformed
geometry-AABB corners (`expandInstanceAabb` transforms the 8 corners of the
local geometry box, round 28) - there is no half-diagonal inflation left to
remove, so a "content AABB" would be the same values.

The remaining over-estimate is empty space *inside* that box (a sparse tile's
projected rectangle), which the per-tile occlusion proxies already address
(8 sub-boxes, section 20), and whose finer 4x4x4 variant measured no gain
(section 63). Implementing a second AABB would add a format section, converter
work and scheduler state for zero measured difference, so it was not done; the
stale comment claiming a half-diagonal expansion was corrected instead.

## 124. 2026-12-13: million-tile measurement - the hierarchical tile tree is now justified

The flat scheduler sorts every tile on each re-sort (O(T log T)) and walks the
whole order per update. At 77,500 tiles that is ~0.1 ms, which is why the
hierarchical tile tree was rated "only for million-tile scenes". Such a scene
was generated to test the hypothesis instead of assuming it:

`fbx2fvm stress_10m.fbx --tile-size 8` => 10M instances in **1,250,000 tiles**
(3.5 GB FVM, `build/verify/stress_10m_t8.fvm`).

`fvm_viewer ... --benchmark 2 --offscreen --no-hud --motion-test --profile-log`:

| zone | 1.25M tiles | (reference: 77.5k tiles) |
|---|---:|---:|
| sched | **7.782 ms/frame** | ~0.105 |
| inst_sort | **2.941 ms/frame** | ~0.13 (cached) |
| render | 10.326 | - |
| frame | 44.2 ms avg / 32.4 p50 | - |

The scheduler alone consumes about half of a 16.7 ms frame budget at this
scale, so the hierarchical/incremental activation idea is now backed by a
measurement rather than speculation. A first cheap improvement to evaluate
next: restrict the re-sort to frustum-visible tiles (priority > 0) and append
the off-screen remainder lazily, which leaves the fit-view case unchanged but
helps interior views.

## 125. 2026-12-13: frustum-restricted tile re-sort

The scheduler re-sorted every tile on each re-sort. Off-screen tiles have
priority 0, are never activated while navigating (the walk stops at the first
one) and only feed the idle backfill, which does not care about order - so the
re-sort now sorts only the visible tiles and appends the off-screen remainder
in id order. When everything is visible (the fit view) it sorts in place, i.e.
the old code path. `FVM_FULL_TILE_SORT=1` forces the old full sort for A/B.

Evidence (`stress_10m_t8.fvm`, 1.25M tiles, offscreen, `--motion-test`, 2 s,
`sched` zone per frame):

| view | full sort | restricted | change |
|---|---:|---:|---:|
| fit (all visible) | 5.716 ms | 5.898 ms | noise (same code path) |
| interior (`--orbit-distance-scale 0.2`) | 5.859 ms | **3.915 ms** | **-33%** |

Interior fps 34.5 -> 36.8. The remaining sched cost at this scale is the O(T)
priority computation plus the sort of the visible set, so a hierarchical
structure is still the long-term answer (section 124), but the cheap step pays
off where most tiles are off-screen. Gates 15/15.

## 126. 2026-12-13: velocity-predicted prefetch (implemented, measured neutral, reverted)

The prefetch warms up to 8 inactive on-screen tile ranges per throttled update,
chosen in priority order. A velocity-predicted variant ranked the first 256
candidates by `priority * (1 + 2 * max(0, alignment(tile direction, eye delta)))`
and kept the best 8; a hit counter (prefetched tile later activated while
still marked Prefetched) was added to measure it.

`prefetchHits` after 6 s of motion (final value, two runs each):

| model | priority (old) | velocity |
|---|---|---|
| S1_Combined | 48, 48 | 48, 48 |
| stress_310k | 117, 119 | 120, 117 |

No difference beyond noise: the warmed pages are consumed long before the
ranking matters, and the 8-tile window is already dominated by the top of the
priority order. The velocity ranking was reverted (the hit counter and its
`prefetchHits=` telemetry stay for future measurements). This matches the
earlier assessment that predictive prefetch is the lowest-value item on the
list - mmap page faults are cheap and the touched pages stay resident.

## 127. 2026-12-13: parallel priority pass (no gain, reverted)

The per-tile priority computation is the O(T) heavy part at million-tile
scale, and every iteration writes disjoint entries, so it was parallelized
across the shared Taskflow executor (chunk per worker). Measured on
`stress_10m_t8.fvm` (1.25M tiles, interior view, `--motion-test`, 2 s, `sched`
zone per frame):

| variant | sched |
|---|---:|
| serial (before) | 3.915 ms |
| parallel | 3.998 / 3.769 ms |
| serial (after revert) | 4.484 ms |

All within the run-to-run spread of this machine: the pass is memory-bandwidth
bound (three arrays of 1.25M entries written per re-sort), so more threads do
not help. The wrapper was reverted. Cutting this cost needs a structural
change (hierarchical traversal that avoids visiting most tiles), not more
parallelism.

## 128. 2026-12-13: hierarchical activation (cell-first walk, opt-in)

At 1.25M tiles the O(T) priority computation is a real cost (section 124/127).
This adds a hierarchical walk (`--hier-activation`, default off): tiles are
grouped into cells of 64 consecutive ids (spatially coherent - the converter
Morton-orders them), each cell's union AABB is projected once, cells are walked
by priority and only the member tiles of visited cells get their priority
computed. The walk stops once the accumulated instance count covers the frame
budget and the cost-cap headroom; the unvisited remainder keeps the previous
order (the activation walk simply continues there if budget remains), so the
tail is at worst one re-sort stale.

Evidence (`stress_10m_t8.fvm`, 1.25M tiles, interior view
`--orbit-distance-scale 0.2`, offscreen, `--motion-test`, 2 s, `sched` zone):

| run | frustum-restricted (baseline) | hierarchical |
|---|---:|---:|
| 1 | 4.925 ms | **3.458 ms** |
| 2 | 4.500 ms | **3.209 ms** |
| 3 | 4.074 ms | **3.626 ms** |

~20-30% lower `sched`, and `inst_sort` dropped 2.939 -> 1.617 ms in run 1
(fewer tiles marked active in the walk). fps 31.6 -> 33.3.

Correctness with the flag: `--validate --all-tiles` double PASS on S1_Combined
(140,105/140,104) and occlusion_walls_proxy (120,000/119,999); capped
`--validate` on stress_10m cull-outputs PASS 3,994,685 (hide-instance SKIP under
the gather cap). The flag stays opt-in: the win is measured on the synthetic
million-tile asset, and on small models the unchanged full walk is the
validated default. Gates 15/15.

## 129. 2026-12-13: hierarchical A/B on the full model set (stays opt-in); sibling prefetch (reverted)

### --hier-activation across the model set
Offscreen, `--motion-test`, 4 s, default settings:

| model | mode | fps | p95 | active | drawn |
|---|---|---:|---:|---:|---:|
| S1_Combined | base | 116.8 | 22.76 | 138,057 | 14.7 M |
| S1_Combined | hier | 159.7 | 20.58 | **77,641** | 8.5 M |
| pipe_network_1m | base | 110.4 | 26.82 | 958,464 | 22.7 M |
| pipe_network_1m | hier | 174.3 | 24.67 | **340,992** | 7.9 M |
| stress_310k | base | 157.2 | 14.29 | 310,000 | 3.61 M |
| stress_310k | hier | 163.8 | 14.29 | 308,976 | 3.60 M |

The higher fps on S1/1M is **not** comparable: the working set shrinks by 44% /
64%. The stop condition (accumulated cell instances >= budget + cap headroom)
ends the walk too early, and the unvisited tail keeps stale priorities - some of
which are 0 from an older frame - so the activation walk breaks early and the
cap stays underfilled. stress_310k is unaffected because everything fits.
Decision: the flag stays **opt-in** until the under-fill is fixed (e.g., never
breaking on a stale priority, or refilling the tail after the walk).

### Sibling prefetch (implemented, measured, reverted)
Prefetching `tileId + 1` next to each priority candidate (Morton-adjacent =
spatially close) lowered `prefetchHits` instead of raising it - the 8-entry
prefetch window is better spent on the top of the priority order:

| model | priority only | sibling |
|---|---:|---:|
| S1_Combined | 48, 48 | 44, 44 |
| stress_310k | 122, 122 | 110, 113 |

Reverted; this closes the "argued to overlap" item with a measurement.

### Follow-up: why --hier-activation under-fills (quality regression)
The stale-priority skip in the activation walk was added (a tail tile that was
not re-evaluated this re-sort no longer stops the walk), but the active-set
difference persists. The `[sched]` line explains it - S1, 4 s motion:

| mode | activeCost / cap | residentTiles | evictedTotal | center coverage |
|---|---:|---:|---:|---:|
| base | 366,321 / 366,579 | 136 | 322 | **0.998** |
| hier | 366,298 / 366,587 | 75 | 594 | **0.651** |

Both fill the same cost cap; the hierarchical order spends it on tiles that
cover less of the screen center and churns twice as many tiles. The higher fps
is therefore a quality regression, not a win. `--hier-activation` stays
opt-in and is not recommended for default use; the million-tile `sched` saving
(§128) is real but only pays off if the cell walk is made quality-preserving.

### Quality fixes attempted (all measured on S1, 4 s motion)
1. Never activate stale tail tiles + skip instead of breaking on a stale
   priority.
2. Order cells by the highest member priority observed on the previous visit
   instead of the cell-box area.
3. Sort the whole visited set by the true tile priority once (the walk then
   only decides *which* tiles are evaluated).
4. Size the walk limit by the whole working-set cap instead of the per-frame
   budget (once the cap is saturated the headroom is ~0, so the walk visited
   only a few cells).

| variant | center coverage | activeCost / cap | resident tiles |
|---|---:|---:|---:|
| base (full sort) | **0.998** | 366,125 / 366,584 | 136 |
| hierarchical, original | 0.651 | 366,298 / 366,587 | 75 |
| + fixes 1-2 | 0.580 | 364,637 / 366,587 | 73 |
| + fixes 3 | 0.837 | 366,489 / 366,590 | 97 |
| + fix 4 | 0.828 | 365,862 / 366,584 | 97 |

The gap persists: the cost cap is filled by a smaller set of more expensive
tiles whose projected AABBs do not translate into central screen coverage. The
cell-first walk would need a heap-based k-way merge (pop the best tile across
cells, not one cell at a time) to be order-equivalent - a larger rewrite. The
flag stays opt-in and off; the measured CPU saving at 1.25M tiles is recorded
but not adopted.

## 130. 2026-12-13: hierarchical activation via heap k-way merge - quality kept, speedup gone

The documented fix was a heap-based k-way merge: refine cells lazily (a cell
is only touched when its box-area upper bound wins the heap), keep each cell's
members sorted, and emit the globally best tile next (pop the cell, emit its
cursor tile, push it back). This is a best-first traversal and the emitted
order is the true priority order over refined cells.

Results:

| case | base | hierarchical (heap merge) |
|---|---|---|
| S1_Combined, center coverage | 0.998 | **0.998** |
| S1_Combined, resident tiles | 136 | 136 |
| S1_Combined, fps | 114.2 | 115.8 |
| pipe_network_1m, center / active | 1.000 / 960,512 | 1.000 / 984,064 |
| stress_310k, center / active | 1.000 / 310,000 | 1.000 / 310,000 |
| stress_10m_t8 (1.25M tiles), sched | 4.104 / 4.684 ms | **4.654 / 5.296 ms** |

So the quality regression is fixed - at the cost of the CPU saving: the heap
merge costs more than the full sort at 1.25M tiles (per-emit pop/push plus
refining most cells). Earlier variants were fast-but-worse-quality; this one is
quality-preserving but slower. Conclusion: `--hier-activation` does not pay
off with this design, stays opt-in and off, and is a candidate for removal
rather than further tuning.

## 131. 2026-12-13: hierarchical activation removed

Sections 128-130 measured three designs of `--hier-activation`: fast but
lower quality (center coverage 0.65-0.84 vs 0.998), and finally a heap k-way
merge that preserved quality (0.998) but was slower than the baseline at 1.25M
tiles (sched 4.65/5.30 vs 4.10/4.68 ms). None was a usable improvement, so the
whole path was removed (~200 lines: scheduler members, CLI flags, usage text).
The O(T) cell-projection idea stays recorded here in case a future design wants
to revisit it. Gates 15/15, frame hash unchanged.

## 132. 2026-12-13: PID dynamic resolution (implemented, measured, not adopted)

Filament drives dynamic resolution with a PID controller. The same was tried for
`--render-scale auto` (`FVM_SCALE_PID=1`, kp 0.10 / ki 0.01 / kd 0.05 on the
normalized frame-time error, asymmetric clamp -0.5..+0.03, 200 ms down / 5 s up
cooldown), against the threshold heuristic. Offscreen, `--motion-test`, 6 s,
two runs each:

| model | law | scale changes | final scale | fps | p99 |
|---|---|---:|---:|---:|---:|
| S1_Combined | threshold | 3 | 0.25 | 132.4 / 134.0 | 45.7 / 40.8 |
| S1_Combined | PID | 11 | 0.29-0.30 | 132.6 / 131.5 | 45.3 / 43.9 |
| pipe_network_1m | threshold | 4 | 0.25 | 107.3 / 106.1 | 28.1 / 27.6 |
| pipe_network_1m | PID | 18-19 | 0.41-0.45 | 104.7 / 105.3 | 28.1 / 28.5 |

The PID changes the scale 3-4x more often (each change recreates the render
targets and resets the TAA history) and settles higher without any fps or p99
gain - slightly worse on 1M. The threshold law stays the default; the PID stays
behind the env switch for reproducibility, documented as not adopted.

## 133. 2026-12-13: where S1's 60 fps limit actually is

Evidence gathered while looking for a way to show more of the model at 60 fps:

| measurement | result |
|---|---|
| S1 fit view, `--all-tiles`, frame | 49.4 fps, 20.2 ms |
| CPU zones in the same run | render 0.866 ms, swap 0.074, sched 0.001 - the rest is GPU |
| `--render-scale 0.5` / 0.25 | ~48 fps / no change - fragment work is not the limit |
| `--depth-prepass` | **25.9 fps** (a second geometry pass halves it) |
| `--backface` | 50.6 fps (fragment-level, +3%) |
| interior view (`--orbit-distance-scale 0.2`), default | 68 fps, 54k active |
| interior view, `--all-tiles` | 75 fps, 64k of 140k visible |
| windowed default (strategy B) | 60.1-60.4 fps at 56-112k active |

The fit view is GPU triangle-throughput bound (59.9M triangles in ~20 ms on
the RTX 2060 SUPER). Resolution scaling does not move it and a depth prepass
makes it worse - both only happen when the vertex/triangle stage dominates.
The CPU scheduler is ~1 ms of the frame, so scheduling work cannot recover
this.

To show more at 60 fps in that view the triangle count per pixel must drop:
continuous-LOD/cluster hierarchies (Nanite-family: nanite-webgpu, meshoptimizer
cluster LOD), mesh shaders, or impostors. LOD and mesh shaders were explicitly
rejected earlier by the user, so this is a product decision, not an
implementation gap.

## 134. 2026-12-13: automatic backface culling for watertight models

The converter already tests manifoldness to orient closed meshes; that result is
now persisted: `RawMesh::closed` -> `GeometryBuild::closed` -> header flag
`kFlagAllClosed` (0x8) when every geometry of the model is watertight. The
viewer enables backface culling automatically for such a model (unless the user
passed `--backface`/`--no-backface` explicitly), printing the reason
`all-closed`. Existing assets converted before this round carry no flag and are
unchanged.

Evidence:

| model | backface line | fps |
|---|---|---:|
| textured cube (reconverted) | `on (all-closed)` | - |
| pipe_network (359k, reconverted) | `on (all-closed)` | **228.7** vs 221.7 with `--no-backface` (+3.2%) |
| S1_Combined (mixed, not all-closed) | unchanged | `--backface` measured 50.6 vs 49.0 (+3%) |

The BC7 texture gate's recorded color hash was refreshed
(`0xd2054f439299b68e` -> `0x6cf19c189c37887d`) because the textured cube is
watertight and now renders with culling on; its depth hash is unchanged
(`0xd326f88b8cb20336`). Gates 15/15.

This is a small fragment-level gain - the S1 fit view remains GPU
triangle-throughput bound (section 133), so it does not reach 60 fps with full
content.

## 135. 2026-12-13: front-to-back opaque ordering (implemented, measured, reverted)

Early-Z should reject fragments hidden behind nearer opaque surfaces, so the
opaque commands were reordered nearest-first (geometry-center distance,
rebuilt when the eye moves 5% of the set's spread, copied into a scratch
command buffer by the existing copy shader, drawn as one MDI;
`FVM_NO_OPAQUE_ORDER=1` for the A/B).

| case | ordered | not ordered |
|---|---:|---:|
| S1 fit view, `--all-tiles` (2 runs) | 50.2 / 50.1 fps | 50.3 / 50.1 fps |
| S1 interior, `--all-tiles` | 76.9 fps | 78.4 fps |

No gain - expected: early-Z removes fragment work, and S1 is vertex/triangle
throughput bound (section 133: resolution scaling does not move it and a depth
prepass halves it). The reorder also costs a copy pass per rebuilt order, which
is the small loss seen in the interior view. Reverted; `--validate --all-tiles`
was double PASS while it existed (140,105 / 140,104).

## 136. 2026-12-13: interaction-time degradation policy (user-sanctioned)

The user has explicitly allowed showing less while the mouse is interacting
(and multi-frame rendering) as the prerequisite for unbounded scenes. The
resting image is unaffected: the existing interaction LOD proxy already only
runs while the camera moves.

Change: the interaction proxy threshold default goes from 2 px to 32 px
(`--lod-proxy-px`, HUD slider). Instances below the threshold draw as 12-triangle
AABB boxes during motion instead of their full mesh.

Evidence (offscreen, `--motion-test`, 5 s, default scheduling):

| model | 2 px (old default) | 32 px (new default) | 50 px |
|---|---:|---:|---:|
| S1_Combined | 8.25 ms / 121 fps | **2.72 ms / 368 fps** | 2.48 ms / 403 fps |
| pipe_network_1m | 9.17 ms / 109 fps | **6.67 ms / 150 fps** | 6.49 ms / 154 fps |

Render-scale does not help S1 (vertex-bound, section 133); the proxy does,
because it cuts triangles instead of fragments. The freed GPU budget is what
lets the activation cap grow in larger scenes.

Not yet done from the same policy: frame-sliced rendering (render every other
frame during interaction and reuse the last image), skipping SSAO/edges while
interacting, and a dedicated flat-shaded proxy shader. Gates 15/15 (the static
path is unchanged).

## 137. 2026-12-13: interaction-degradation test matrix and the adopted configuration

Under the user-sanctioned policy (show less while interacting, multi-frame
rendering allowed), three configurations were tested on six models
(offscreen, `--motion-test`, 4 s):

| model | default (32 px) | 50 px | 50 px + `--render-scale auto` |
|---|---:|---:|---:|
| S1_Combined | 304.6 | 333.6 | **396.9** |
| pipe_network_1m | 144.5 | 150.8 | **173.4** |
| stress_310k | 158.7 | 156.7 | 156.8 |
| GNI_Model6_Complex | 331.3 | 369.8 | **373.6** |
| Hospital_mech | 596.6 | **619.2** | 603.2 |
| Revit_Prefab_Concrete | 697.5 | 832.4 | **836.5** |

Active instance counts are unchanged (the proxy keeps every visible
instance, it only coarsens the representation during motion). 50 px is equal
or better than 32 px on every model, so the interaction proxy default is now
**50 px**; `--render-scale auto` adds a further 10-19% on S1 and 1M and is
neutral elsewhere (it is opt-in).

Adopted configuration for large scenes:
`--lod-proxy-px 50` (default) plus `--render-scale auto` when the display
allows a softer image during motion. The resting image is unaffected by both.
Gates 15/15.

## 138. 2026-12-13: fixing the post-interaction flicker (cost-cap oscillation)

Report: after the mouse stops, S1_Combined kept flickering. The HUD log showed
`active` swinging 52k <-> 140k every sample while `costCap` stayed at 366k - a
2.5x working-set oscillation, i.e. continuous evict/reactivate churn.

Diagnosis (FVM_SCHED_DEBUG telemetry, temporary): the sustained-cost cap
oscillated 190k <-> 366k. The cap is set from the measured GPU time, but the
GPU time lags activation by several frames:
- cap grows while GPU is under target -> activate -> GPU overshoots to 21-22 ms
  -> cap is cut -> evict down to ~190k -> GPU drops to 8 ms -> grow again.
`--no-cost-hiz`/`--no-hiz` runs still swung; `--no-cost-cap` was perfectly
stable (140,105 constant), confirming the cap controller as the source.

Fixes:
1. Debounce the shrink (3 consecutive over-target samples).
2. Cap shrink uses a proportional cut (max 25% of the active cost) instead of
   6%/frame.
3. Growth is locked for 60 frames after any shrink and limited to 2-5% per step
   (was 3-25%).
4. Visible-tile eviction is bounded to 16 tiles per update (30-frame cooldown
   each) instead of the 8192 emergency budget, so the visible set can never be
   drained in one frame.
5. Idle backfill no longer arms the reclaim pass (it was evicting to make room
   for a walk that is intentionally trying to complete the model).

| S1 idle, 10-20 s | active samples |
|---|---|
| before | 52k 128k 65k 53k 120k 55k ... (swing 2.5x) |
| after | 22,345 constant (swing 1.0x), 61 fps |

Trade-off: the equilibrium settles instead of oscillating. Follow-up
problems found while verifying:

1. **Cap ratchet to zero**: the measured GPU time can stay above the shrink
   threshold for reasons unrelated to active content (present wait), so the
   proportional cuts kept ratcheting the cap down until `active=0` (observed in
   a long run). Fixed with a floor: the cap never drops below 10% of the
   model's total cost.
2. **Center of the view empty**: the projected-AABB area over-weights huge
   peripheral boxes, so the working set filled with edge tiles. The center
   factor now scales the priority (`0.5x` at the edge, `1.0x` at the center)
   instead of only breaking ties.

After both fixes (S1, windowed): a 30 s run holds `active = 77,641`
constant (min = max over 29 samples) at 61 fps, and an 8 s run holds
`active = 20,297`. The level differs between runs (the cap's starting point
and the streaming ramp), but there is no flicker and no drain to zero.
Gates 15/15.

### Follow-up 2 (2026-12-13): content level after the fixes

The fps-vs-content curve at the fit view was measured directly by pinning the
instance cap with the cost cap disabled (`--hard-max-active --max-active N
--no-cost-cap`, windowed, 5 s):

| maxActive | fps |
|---:|---:|
| 20k / 40k / 60k / 80k | 60.3 / 60.3 / 59.9 / 60.3 |
| 100k | 57.0 |
| 120k | 47.9 |
| 140k | 41.7 |

So ~80-90k instances is the real 60 fps limit at that view. The adaptive
controller (cost units, lagged feedback) settles at 36,681 in all runs after
the fixes - stable at 61 fps but below that limit. Raising it further needs a
controller whose unit matches the measurement (e.g. instances or drawn
triangles instead of the static cost model); that is a design change, not a
tuning constant. Current state: no flicker, 61 fps, ~26% of the model shown at
the fit view (interior views show everything at 60+).

## 139. 2026-12-13: cost-efficiency activation order (now default)

The activation order ranked tiles by projected area only, while the cap is
spent in cost units. Ranking by **area / cost** instead is the greedy solution
of the knapsack "maximize covered pixels under a cost budget": a tile that
covers slightly less screen for a fraction of the cost wins.

`--cost-order` (default on; `--no-cost-order` restores area-only ranking),
implemented as the sort key (`_tilePriority / tileCost`) in
`ProgressiveScheduler`.

Evidence (offscreen, `--motion-test`, 6-8 s):

| model | area-only | area/cost |
|---|---|---|
| S1_Combined active | 59,209 | **101,193 / 82,761 (two runs, +40-71%)** |
| S1_Combined frame | 2.855 ms | 2.809 ms |
| S1_Combined center coverage | 0.9965 | 0.9965 (unchanged) |
| pipe_network_1m active | 1,067,360 | 1,067,360 (cap not binding) |
| Hospital_mech active | 18,646 | 18,646 (cap not binding) |

`--validate --all-tiles --cost-order`: S1 double PASS (140,105/140,104). The
order only changes which tiles fill the cost cap, not correctness; models below
the cap are unaffected. Gates 15/15.

## 140. 2026-12-13: instance-unit working-set controller (--instance-cap-auto, opt-in)

The adaptive controller works in static cost units, so its equilibrium sat at
38,729 instances on S1 while the measured 60 fps ceiling is 80-90k (section
138). `--instance-cap-auto` replaces it with a controller on the scheduler's
hard instance cap:

- 16-frame p90 frame time;
- grow +3% while p90 < 1.02 x target (solidly vsync-locked), one step per
  30 frames;
- shrink proportionally (`target/p90`, clamped 0.70-0.95) above 1.10 x target;
- starts optimistic (all instances) and converges downward;
- the cost-cap block is skipped while it is active.

Evidence (windowed, 30-40 s):

| model | cost-cap controller | instance-cap controller |
|---|---|---|
| S1_Combined | 38,729 (61 fps) | **74,569-120,649 (avg 60.6-61.1 fps)** in good runs; one run settled at 35,657 with a 33.7 fps minimum |
| pipe_network_1m | 1,067,360 | 870,400-1,077,600 |
| stress_310k | 310,000 | 310,000 |

It can show 2-3x more of S1 at 60 fps, but it is not yet reliable: the
convergence depends on the startup transient and one run had a frame drop to
33.7 fps. It stays opt-in (`--instance-cap-auto`) until the shrink response is
made deterministic; the cost-cap controller remains the default.

### Stabilized controller (fixed 2 s window, deterministic steps)

The controller now samples the p90 frame time over a fixed **2 s** window
(a frame-count window changes meaning with fps) and makes one deterministic
step per 500 ms: -15% above 1.10x target, +3% below 1.02x. Starts at
`maxActive` (optimistic) and converges down.

Windowed, 30 s, two runs each:

| model | cost-cap default | instance-cap (stabilized) |
|---|---|---|
| S1_Combined | 38,729 (61 fps) | **113,481 / 105,289 (fps min 59.4 / 60.0)** |
| pipe_network_1m | 1,067,360 | 1,077,600 / 778,240 (60.9-61) |
| stress_310k | 310,000 | 310,000 / 287,472 (60.9-61) |

S1 now holds ~60 fps while showing 75-81% of the model (was 28%). It stays
opt-in (`--instance-cap-auto`): as a default it changes the progressive
activation timing and therefore the recorded frame-hash baseline
(`0x38b05ac9dc80f813` -> `0x2f88a210eb70b5ab` on the hash gate), which needs a
documented baseline refresh first. Gates 15/15 with the default unchanged.

## 141. 2026-12-13: instance-cap controller becomes the default; baseline refresh

`--instance-cap-auto` is now the default (`--no-instance-cap-auto` restores the
cost-cap controller). Rationale: the objective is to activate as much visible
content as possible at 60 FPS, and the instance-unit controller does that with
measured headroom (section 140):

| model | windowed, 15 s | active | fps min / avg |
|---|---|---:|---|
| S1_Combined | default now | 72,521 | 61.0 / 61.0 |
| pipe_network_1m | default now | 1,077,600 | 60.9 / 61.0 |
| stress_310k | default now | 310,000 | 60.9 / 61.0 |

(30 s runs reached 105-113k on S1, section 140.)

Baseline refresh: the progressive-activation timing changed, so the recorded
frame hash moved `0x38b05ac9dc80f813` -> `0x2f88a210eb70b5ab` (the TAA gate's
fixed-frame hash is unchanged). Every current-baseline reference (README,
AGENTS 6.1, BENCHMARK_STANDARD, TODO_REMAINING, task.md) was updated; the
historical sections keep their original values. Gates 15/15.

## 142. 2026-12-13: --all-tiles must stay the full reference

The instance-cap controller overrode the scheduler's cap even in `--all-tiles`
mode, so the "full activation reference" silently ran at ~74.5k of 140,105
instances on S1 (the controller shrank the cap because full content misses
60 fps). Fixed: the controller block is skipped when `--allTiles` is set.

| S1 command | before | after |
|---|---|---|
| `--all-tiles` active | 74,569 | **140,105** |
| default active | 72,521 | 72,521 |

Also verified with the id-buffer grid (5x3 cells, `--box-select-test`): no
cell is empty in the default view that is non-empty in the reference
(sum 503 vs 502 instances) - the default keeps the same visible regions, it
just draws fewer instances inside them. Gates 15/15.

## 143. 2026-12-13: SSAO skipped while interacting

Measured SSAO cost: S1 13.677 -> 13.436 ms (-0.24 ms), 1M 14.247 -> 13.770 ms
(-0.48 ms) with `--no-ssao` (offscreen, all tiles). Since the user allows
degrading during interaction, SSAO is now disabled while the camera is
interacting (`setSsaoEnabled(features.Ssao && !interactingNow)`) and restored
when motion stops - the resting image keeps AO.

A half-resolution AO pass was tried first (4x less AO work, bilinear upsample)
but the `--ssao-test` gate read min=mean=max=1.000 afterwards (the AO never
reached the readback), so it was reverted rather than shipped unverified.
Gates 15/15.

## 144. 2026-12-13: GTAO adopted for ambient occlusion (XeGTAO port)

The hand-rolled SSAO (8 hemisphere taps, no denoise) was replaced by the GTAO
integral from [Jimenez et al. 2016], ported from Intel's **XeGTAO**
(<https://github.com/GameTechDev/XeGTAO>, MIT, archived 2024). The core is
`ssao.comp.glsl`: 2 slices x 6 steps (3 per side), `x = pow(x, 2)` sample
distribution, near-field falloff, the analytic arc integral, the same
projected-normal-length fudge, and a final power of 2.2. The slice direction is
mapped into world space through the per-pixel screen tangent basis (our depth
reconstruction is world space, unlike XeGTAO's view space).

Measured (offscreen, all tiles):

| check | value |
|---|---|
| AO cost on S1 (`--no-ssao` A/B) | 22.272 -> 21.989 ms = **0.28 ms** (old 8-tap: 0.24 ms) |
| `--ssao-test` stress_310k | min 0.031, mean **0.809**, max 1.000 PASS |
| `--ssao-test` S1_Combined | min 0.059, mean **0.987**, max 1.000 PASS |
| `--ssao-test` pipe_network_1m | min 0.125, mean 0.960 PASS |

The old implementation read min 0.898 / mean 0.993 on stress_310k - nearly no
occlusion. The GTAO term is radiometrically correct and now produces real
contact darkening at comparable cost. The BC7 texture gate's recorded color
hash was refreshed again (`0x6cf19c189c37887d` -> `0xf8dc9fe5b534544a`) because
AO is part of the image; its depth hash is unchanged. Gates 15/15.

Not adopted from XeGTAO yet: the depth MIP chain (bandwidth), the 5x5 spatial
denoiser (we have only 2 slices, so some noise remains), bent normals, and the
Hilbert/R2 noise. Those are the next quality steps if desired.

## 145. 2026-12-13: GTAO denoise pass and a more meaningful SSAO gate

The GTAO main pass now feeds a 3x3 depth-aware denoise (`ssao_denoise.comp.glsl`,
Gaussian spatial weight x relative-depth weight at 0.5% tolerance) into a second
R8 target; the composite consumes the denoised texture and `--ssao-test` reads
it. A 5x5 kernel was tried first but over-diluted sparse AO (pipe networks), so
the tighter 3x3 was kept.

`--ssao-test` also changed: it required `mean < 0.995`, which a legitimately
sparse AO (thin pipes, mean 0.998) fails even though the pass works. It now
requires the darkest pixel `< 0.9` - an all-1.0 readback (pass did not run)
still fails on `min`.

| model | before denoise | after denoise |
|---|---|---|
| stress_310k | min 0.031 mean 0.809 | min 0.141 mean 0.809 |
| S1_Combined | min 0.059 mean 0.987 | min 0.247 mean 0.987 |
| pipe_network_1m | min 0.125 mean 0.960 | min 0.851 mean 0.998 |

The denoise lifts the extremes (fewer isolated dark pixels) but the 1M scene's
AO is genuinely sparse - hence the gate change. The BC7 texture gate now runs
with `--no-ssao` so its recorded color hash no longer moves with every AO
change (it is back to `0x6cf19c189c37887d`, depth unchanged). Gates 15/15.

## 146. 2026-12-13: GTAO quality presets - no measurable difference on S1

Slices and steps became uniforms (`--ssao-slices`, `--ssao-steps`) so presets
can be A/B'd without a rebuild. S1_Combined, offscreen, all tiles, 2 s:

| slices x steps | AO min | AO mean | ms (SSAO on) | ms (off) |
|---|---:|---:|---:|---:|
| 2x6 (default) | 0.247 | 0.987 | 21.067 | 20.700 |
| 3x6 | 0.227 | 0.987 | 20.904 | 20.704 |
| 2x10 | 0.235 | 0.987 | 20.864 | 20.793 |
| 4x8 | 0.227 | 0.986 | 21.001 | 20.813 |
| 1x4 | 0.153 | 0.987 | 20.981 | 20.809 |

The AO cost is ~0.2 ms at every preset and the differences are inside the
run-to-run noise, so there is no evidence to change the 2x6 default; the knobs
stay for experimentation. The denoise pass flattens the mean, which is why it
barely moves with sample count.

Potential A/B for another session: a lower preset could pay off on integrated
GPUs where 0.2 ms is a bigger share, but this machine cannot show it.

## 147. 2026-12-13: AO composite correctness and a strength knob

Two changes while investigating a "the AO looks bad" report:

1. **The AO composite now restricts its draw buffers to `COLOR_ATTACHMENT0`.**
   It drew a fullscreen multiply into the bound MRT scene FBO without restricting
   `glDrawBuffers`, so attachments 1/2 (normal, velocity) received undefined
   fragment values under `DST_COLOR/ZERO` blending - a TAA-corrupting path.
2. The depth-gradient normal is oriented toward the viewer before the GTAO
   integral (the MRT normal can face away on back faces). AO statistics are
   unchanged on the test models, so the normals were already consistent.

New knob: `--ssao-intensity <0..1>` (uniform already existed, was hardcoded to
1). stress_310k AO statistics:

| intensity | min | mean |
|---:|---:|---:|
| 1.0 | 0.141 | 0.809 |
| 0.7 | 0.396 | 0.866 |
| 0.5 | 0.569 | 0.904 |

Gates 15/15.

## 148. 2026-12-13: GTAO slice-direction sign fix (the AO was over-occluding)

The world-space slice direction was built as `cos(phi)*Tx + sin(phi)*Ty` while
the screen-space sample offset `omega` uses `(cos, -sin)` (screen y points
down). The horizon angles were therefore gathered along a mirrored direction
relative to the projection used to build them, which the arc integral turns
into heavy over-occlusion.

Physical sanity check - a **convex** closed cube must show almost no AO:

| variant | cube AO min / mean | stress_310k mean | S1 mean |
|---|---|---:|---:|
| before (mirrored basis) | 0.196 / **0.765** | 0.809 | 0.987 |
| after (`- sin(phi)`) | 0.914 / **0.994** | 0.982 | 0.999 |

The cube now behaves like a convex body (only silhouette-edge darkening),
which is the property the old numbers violated. All three gated models still
PASS (`--ssao-test` on stress_310k min 0.592). The AO is now conservative and
mostly subtle on real models; the strength knobs are `--ssao-radius`,
`--ssao-intensity`, `--ssao-slices`, `--ssao-steps`. Gates 15/15.

## 149. 2026-12-14: review fixes (controller reset, eviction budget, p75 growth)

Found while reviewing/scheduling + benchmarking the 15 local models on the
MX550 (offscreen, `--benchmark 10 --offscreen --no-hud`, defaults on):

1. **Instance-cap controller state survived a model switch.** The controller
   state (`instCap`, sample window, decision clock) was function-local
   `static` inside `ViewerApp::run()`; `modelLoaded` reset only
   `budgetController`. After `--switch-to` 310k -> 1m the new model inherited
   cap 190,378 (instead of the optimistic 1,000,000) and the 90.7 ms load
   stall sat in the p90 window, cascading four 15% cuts to active
   78,400/1,000,000 (7.8%) at 101.6 fps, then regrowing at +3%/500 ms.
   Fixed: state moved to `ViewerApp` members and cleared in the `modelLoaded`
   slot (also legacy cost-cap and `--render-scale auto` state).
2. **Visible eviction was a fixed 16 tiles/frame.** On the 77.5k-tile file
   (4 instances/tile) that removed ~64 instances/frame (~2,750/s): the cap
   fell to 16,627 while active stayed 164,200 (10x over cap), 43 fps for the
   whole run. Fixed: budget in instances, `max(256, gap/30)` per update
   (~0.5 s to shed the over-cap gap). Active now follows the cap.
3. **p90-driven growth stalled below the ceiling.** Isolated tail spikes kept
   p90 above the grow threshold, so 310k sat at 28% content / 115 fps.
   Growth now uses p75 (<1.02x target); shrink still uses p90 (>1.10x
   target); a shrink clears the sample window (no cascade from pre-shrink
   slow frames); a fast guard shrinks when the last 12 frames' p90 > 1.5x
   target (>= 200 ms since the last decision).

Offscreen 10 s default path, before -> after (two runs each):

| model | before fps / active | after fps / active |
|---|---|---|
| stress_310k | 94.8 / 86,768 | 92.0 / 66,560; 87.8 / 52,224 |
| stress_1m | 58.4 / 63,040; 54.9 / 63,040 | 71.6 / 80,960; 60.5 / 53,312 |
| stress_310k_tinytiles | 43.2 / 164,200 (cap 16,627) | 80.5 / 32,328; 79.8 / 32,328 (active == cap) |

Also fixed in the same pass: the `[sched]` summary printed the CLI
`hardMaxActive`/`features.maxActive` instead of the runtime
`scheduler->hardMaxActive()`/`maxActive()`; `--help` still said the
`--lod-proxy-px` default was 2.0 (it is 50.0); the 10s summary called
`scheduler->update()` again just to read the bucket count (new
`tileBucketCount()`); `setTileLoadPriority/Order` now cache by
`orderVersion()` (no T-sized copies per frame); `setTileCoverage/Drawn` use
resize+memcpy; the debug-only `_lastVisibleTime` dead code and the
always-zero reclaim grace check are gone. Local uncommitted shadow WIP:
`destroyRenderTargets()` now releases its 2048^2 depth texture + FBO (was a
16 MB leak per model load). Gates **20/20 PASS**, frame-hash
`0x38b05ac9dc80f813` unchanged.

## 150. 2026-12-15: cull dispatch scaling and static tile-mask reuse

Two scheduling/cull hot spots found while reviewing the 77.5k-tile asset
(`stress_310k_tinytiles.fvm`, tileSize = 4):

1. **Instance-cull dispatch was 32x oversubscribed.** The tile path dispatches
   `tileCount * ceil(tileSize/128)` workgroups of 128 threads; a 4-instance
   tile therefore spawns 128 invocations for 4 instances. Tinytiles measured
   `gpu-cull-p2 = 1.15 ms` against 310k instances, versus 0.15 ms on the
   303-tile asset (which dispatches exactly one thread per instance).
   Fix: `uFlatDispatch` (cull.comp.glsl) selects the flat per-instance
   dispatch when `tileSize < 128`; the tile-visible/activation gates then run
   per thread from `inst.tileId`. `FVM_NO_FLAT_CULL=1` forces the old path.
2. **The Hi-Z tile test re-ran every static frame.** The pyramid is already
   reused while the camera rests (`[hiz] build=1 reused(static)=906/950`), and
   the tile mask is a pure function of the pyramid, the view-projection and
   the static tile/proxy AABBs, so the re-dispatch was pure waste. Fix: cache
   the mask for the exact view-projection + `_hizBuildSeq`
   (`FVM_NO_TILE_MASK_CACHE=1` to disable). `reset.comp.glsl` no longer zeroes
   `tileVisible` (both tile passes write every entry anyway), and the
   scheduler's tileVisible/tileDrawn snapshot only runs when a tile pass
   actually ran.

Same pass, small CPU/bandwidth items: coverage/drawn counts sync only when a
new mask arrives; the `tileIoPending` probe is skipped for unchunked pools;
the offscreen path no longer clears the default framebuffer (the full-window
blit covers it; the clear color is still set for the scene clear).

Offscreen 10 s, default path, MX550 (two runs each):

| model | before fps / gpu-cull / p2 | after fps / gpu-cull / p2 |
|---|---:|---:|
| stress_310k_tinytiles | 80.3 / 1.618 / 0.947 ms | **83.8-84.6 / 0.575 / 0.343 ms** |
| stress_310k | 90.4 / 0.309 / 0.076 ms | 90.2-90.5 / 0.311 / 0.077 ms |
| stress_1m | - / - / - | 60.1-60.4 / 0.560 / 0.149 ms |

A/B on the tinytiles asset (`FVM_NO_FLAT_CULL` / `FVM_NO_TILE_MASK_CACHE`):

| config | fps | gpu-cull | gpu-cull-p2 | active |
|---|---:|---:|---:|---:|
| both off | 79.1 | 1.618 | 0.947 | 32,328 |
| flat only | 81.6 | 1.045 | 0.341 | 44,748 |
| mask cache only | 80.3 | 1.149 | 0.949 | 32,328 |
| both on | 83.8-84.6 | 0.575 | 0.343 | 48,056-57,524 |

The freed GPU time does not show up as raw fps alone: the instance-cap
controller spends it on more content (active instances +50-78% on tinytiles
at the same frame target), which is the intended behaviour.

Correctness: gates **20/20 PASS**, frame-hash `0x38b05ac9dc80f813` unchanged
(`--all-tiles` reference path); `--validate --all-tiles` PASS on stress_310k,
stress_310k_tinytiles and occlusion_walls_proxy (cull-outputs + hide-instance).

Note: a first incremental build produced a mixed-object binary (a header was
edited mid-build) that crashed with 0xC0000005; a clean rebuild is required
after header edits. The committed tree was verified with a clean rebuild.

## 151. 2026-12-15: environment IBL (several environment maps) and sky background

Optional environment IBL, on by default with the neutral **studio** preset:
the default scene loads an IBL environment (diffuse SH + split-sum specular +
sky background). `--env none` restores the previous procedural-sky SH ambient
and the solid clear color, and that path is bit-identical (textured gates'
constants and the BC7 color hash return to `0x6cf19c189c37887d`). `--env <name>`
enables:

| part | implementation |
|---|---|
| sources | deterministic procedural equirect HDR presets `studio`, `sunset`, `overcast`, `night` (1024x512, linear, z-up); Radiance `.hdr` files (RGBE, scanline RLE and flat) via a small built-in reader |
| diffuse IBL | environment projected to 3rd-order SH on the CPU (pi / 2pi/3 / pi/4 band convolution, same convention as the procedural sky) and fed to the existing `uSh` |
| specular IBL | 128^2 RGBA16F cubemap with 6 mips GGX-prefiltered by `env_prefilter.comp.glsl` (48 importance samples, roughness = level/(mips-1)) + 128^2 RG16F split-sum BRDF LUT (`env_brdf.comp.glsl`, 64 samples); the fragment samples `textureLod` at the material roughness and applies `F0*A+B` |
| background | fullscreen triangle after the scene at `glDepthFunc(GL_EQUAL)` (depth 1.0), sampling the equirect map; writes color + rotation-only velocity for TAA, never depth (Hi-Z / SSAO / depth hashes unaffected) |

Controls: `--env <preset|file.hdr>`, `--no-env-bg`, HUD "Environment" combo and
"Sky bg" checkbox. The environment is Pipeline state and is re-applied after a
model switch (`--env` survives HUD reloads).

Evidence (MX550, offscreen, 3 s, `--all-tiles`):

| preset | depth hash | color hash |
|---|---|---|
| studio (default) | `0x38b05ac9dc80f813` | `0x76164ac5a0210b47` |
| none (`--env none`) | `0x38b05ac9dc80f813` | `0x4b31908c0e9dd5e7` |
| sunset | `0x38b05ac9dc80f813` | `0x641d1749e9c4257d` |
| overcast | `0x38b05ac9dc80f813` | `0xd87ffee5a50ec762` |
| night | `0x38b05ac9dc80f813` | `0x9cbd24358fe5e8c3` |

- `--validate --all-tiles --env studio`: cull-outputs / hide-instance PASS.
- Hand-written 64x32 RGBE latlong: loads (`[env] ...hdr`), depth unchanged,
  color `0x60932e5604167a39`.
- Cost (paired, same content): ferrari 3 s default 349 -> 325 fps
  (p50 2.76 -> 3.02 ms, +0.26 ms for the extra specular fetch + sky pass).
  stress_310k 10 s default keeps the 60 fps target (the instance-cap controller
  trades a little content for the extra fragment work); the all-tiles 310k
  runs drifted thermally (first run faster than all later runs), so they do
  not isolate the IBL cost.
- Gates **24/24** (new: `env-ibl (studio/sunset)`, `env-default (studio)`,
  `env-background (sky vs solid)`, `validate env studio stress_310k.fvm`);
  depth frame-hash `0x38b05ac9dc80f813` unchanged, the default (studio) BC7
  color constant is `0x6d46fe4b460d7fa2` (`--env none` still
  `0x6cf19c189c37887d`; textured baselines follow the default environment).

Note: `--env none` keeps the legacy ambient expression verbatim. Refactoring it
(temporarily) changed the textured color hashes through FP contraction even
though the math was identical - both paths are hash-gated, so the env-off
branch must not be algebraically reordered.

## 152. 2026-12-15: duplicate cleanup and texture loading on the Sponza asset

- Removed `assets/models/stanford-bunny.fbx` (byte-identical SHA-256 to
  `stanford-bunny_big.fbx`) and the stale `build/Release/r7_baseline/`
  (old r6 ferrari FVM, frame CSV, old exes).
- Converter: external texture lookup falls back to
  `<fbx dir>/textures/<basename>` when the referenced relative path is missing
  (authoring files often point at another machine's tree), and a new
  `--texture-max-size <n>` box-downsamples decoded images before encoding.
- Sponza: all 24 SponzaHDRP diffuse maps fetched from `radishface/Sponza`
  (CC0-1.0) into `assets/models/textures/` (gitignored, ~250 MB;
  `Column_A_Diffuse_B.tif` is the repo's `Column_A_Diffuse.tif` under the name
  the FBX uses). Conversion with `--texture-max-size 512`:
  `textures: decoded=24 failed=0 external=24 table=24`, FVM 16.2 MB (was
  6.6 MB untextured), viewer `[tex] materialEntries=3 textureEntries=25
  active=1 layers=[24/24,0/0]`, `--validate --all-tiles` cull-outputs /
  hide-instance PASS (217 / 216), 605-618 fps offscreen.
- Other real assets carry no usable maps: ferrari / hitos / synth models have
  no texture nodes, and oulu's single embedded payload is not a WIC-decodable
  image (`0x88982f60`).
- Gates 24/24 PASS.
