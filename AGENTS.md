# fbxViewer - Agent Instructions

## 1. Project goal

Build a C++20 / OSG 3.6.x / OpenGL 4.6 GPU-driven renderer that converts FBX
assets into a custom compact format, then displays **310k native FBX instances**
with:

- per-instance visibility toggling,
- GPU picking,
- per-instance property queries,
- progressive / streaming rendering,
- Navisworks-like display quality with low RAM/VRAM footprint.

## 2. Environment (verified 2026-12-02)

| Item | Value |
|---|---|
| Workspace | `D:/gitProject/fbxViewer` |
| OS | Windows, shell: Git Bash |
| CPU compiler | MSVC 14.44.35207 / VS2022 (D:/VS2022), C++20 |
| CMake | 3.31, Visual Studio 17 2022 generator, x64 |
| OSG | 3.6.5, vcpkg `D:/vcpkg/installed/x64-windows`, MSVC ABI |
| OpenGL | 4.6 Core confirmed (Intel Iris Xe, 32.0.101.7088) |
| Target GPUs | RTX 2060 / Quadro RTX 6000 |
| Local test GPU | NVIDIA MX550 2 GB + Intel Iris Xe (lower spec than target) |
| Local libs | GLM, meshoptimizer, zlib1, TaskFlow 3.11 (Filament vendored), ufbx (vendored) |

### Build

```bash
cmake -S D:/gitProject/fbxViewer -B D:/gitProject/fbxViewer/build \
  -G "Visual Studio 17 2022" -A x64 \
  -DOSG_ROOT="D:/vcpkg/installed/x64-windows"
cmake --build D:/gitProject/fbxViewer/build --config Release
```

Note: Ninja generator fails because `rc.exe` is not on PATH in this shell;
use the Visual Studio generator.

### Output layout

- `bin/` is the shippable runtime folder: the 4 executables (fvm_viewer,
  fbx2fvm, fbx_direct, gl_probe), the minimal OSG DLL set (OpenThreads, osg,
  osgDB, osgGA, osgText, osgUtil, osgViewer, zlib1 — the exact set the exes
  load, verified with ldd), plus auto-copied `shaders/` and `fonts/`.
  `CMAKE_RUNTIME_OUTPUT_DIRECTORY` points here; POST_BUILD copies follow
  `$<TARGET_FILE_DIR>` automatically.
- `build/` holds intermediates only: static libs, obj/pdb, CMake state, and
  scratch assets (`bench/`, `r7_baseline/`). Debug config also outputs there
  (`CMAKE_RUNTIME_OUTPUT_DIRECTORY_DEBUG`) so debug never overwrites the
  release binaries in `bin/`.

## 3. Network constraints

- `curl` to `github.com` / `raw.githubusercontent.com` fails TLS in Git Bash.
- Python `urllib` with `ssl.CERT_NONE` and retries works for GitHub raw / releases
  and HuggingFace, but may stall; prefer small chunked downloads and verify sizes.
- npm registry and PyPI are reachable.

## 4. Architecture decisions

- Format: `.fvm` custom binary (v3). Geometry is quantized (int16 positions)
  and oct-encoded (int8 normals). Instances reference a shared geometry and
  store a compact transform; property data is held in a flat blob inside the
  file. The section directory is serialised **field by field in little endian**
  - never by struct copy - so the wire format does not depend on compiler
  padding.
- Load: the file is memory mapped (`CreateFileMapping` + `MapViewOfFile`) and
  the mapped pointers are handed straight to `glBufferData`. No intermediate
  copy of the bulk arrays. 40.9 MB loads in 0.2-0.7 ms.
- Rendering: GPU-driven. A compute shader performs frustum + visibility
  culling, builds compact draw lists and indirect draw commands; the draw pass
  uses `glMultiDrawElementsIndirect`. No per-instance CPU draw calls.
- Geometry id travels in the indirect command's `baseInstance` and reaches the
  vertex shader through `gl_BaseInstance`, so one draw call covers thousands
  of geometries.
- Per-frame reset: a reset compute shader zeroes only the field the cull
  shader mutates (`commands[g].instanceCount`). Doing it on the CPU stalls the
  pipeline on the in-flight draw.
- Cull outputs live in an 8-slot ring; the HUD reads a slot whose
  `glFenceSync` has already signalled, so the readback never stalls the loop.
- Picking: a **1x1** R32UI target with a projection skewed onto the cursor
  pixel, instead of a full-size id buffer.
- Progressive rendering: instances are bucketed into spatial tiles and
  activated in priority order across frames, with a per-frame budget.
- Concurrency: Taskflow 3.11 for the converter's geometry / quantisation /
  instance stages. `UfbxThreadPool` bridges ufbx's own thread pool to
  `std::thread`.
- Correctness gate: `fvm_viewer --validate` asserts that the per-geometry
  visible counts agree with the indirect draw commands and that no geometry
  overflows its compact list. Run it after any change to the cull or reset
  path.
- Code/comment language: English. User-facing replies: Simplified Chinese.

## 5. User preferences

- Conclusions first, then structured reasoning; tables are welcome.
- Absolute paths in tool calls.
- Verify every build with a real compile; never report uncompiled frameworks as done.
- Long-running downloads/tests must run in background.
- No git push without explicit approval.
- Record durable decisions in this file and in `.workbuddy/memory/`.

## 6. 当前状态（2026-12-03，第 6 轮，埋点/信号/Taskflow 并行）

### 6.0 第 24 轮补充（2026-12-05，显示/调度对齐差距专项审阅）

- 对照 Navisworks 显示能力逐项核对代码后，差距按视觉影响排序写入
  `docs/PARITY_ROADMAP.md` §7：**P0 = 着色加边（需转换器边抽取 →
  FVM section 13 + LINES indirect pass）与 MSAA（traits 无 samples，
  一行改动）**；P1 = 显示模式切换 / 多选与隔离（选中状态升级
  per-instance SSBO 掩码）/ SSAO（复用 Hi-Z 金字塔）/ 逐面材质与纹理；
  P2 = 排序透明（tile 眼距序免费）/ 剖切（ClipDistance + cull 平面）/
  背景与光控。已达成锚点：PBR（GGX+ACES+gamma，aa8dd7a）、逐实例
  颜色、选中 tint、Hi-Z。
- 调度对照同轮审阅（§8）：**P0 = V 项遮挡回流（`setVisibleTileMask`
  随 CPU 遮挡删除后，Hi-Z 的 tileVisible 不再回馈调度——复用 8-slot
  环形读回即可）与渲染级降载（预算只管流入；对齐出口是 LOD 代理而非
  恢复 interactiveCap）**；P1 = 预测性 IO/out-of-core（文件已 tile 序，
  只差分段容器+预测）、`--target-fps` 默认关；P2 = 驱逐不回收显存
  （归 4.5）。§8.3 存档澄清第 8 轮"几何永不消失"与
  NAVISWORKS_PIPELINE §3 "丢弃细节"的解释关系。
- 同步修正 §1/§2 过时描述：CPU 遮挡/掩码通道已删（第 21 轮）、
  遮挡现状 = Hi-Z 默认开、光照现状 = PBR、帧预算/渐进显示行补 §8
  交叉引用。

### 6.0 第 7 轮补充（2026-12-04，调度优先级按 Navisworks P=f(D,A,V) 重写）

- `ProgressiveScheduler` 旧实现只有 D+A（角尺寸）且激活游标单调前进；
  重排后新视角 tile 排在游标"身后"，出现"转到某处一直不加载"。
- 现实现：`setViewProjection()` 提取 6 个视锥平面（与 tile_cull 同语义），
  优先级 = 投影 AABB 像素面积，视锥外为 0；每帧从队首重新遍历，导航时
  （`setBackfill(false)`）遇 0 优先级即停，静止 300 ms 后回填全模型。
  详见 `docs/PARITY_ROADMAP.md` 4.2 与 `docs/NAVISWORKS_PIPELINE.md` 4.1。
- 另修复 `lastInputTime` 把每帧 `FRAME` 事件当输入 → 预算长期钳在 1024/帧；
  现在只认 PUSH/RELEASE/DRAG/SCROLL/DOUBLECLICK/KEY，空闲后回到 4096/帧
  （10M 实例实测 18k/s → 74k/s）。
- 回归探针：`build/verify/sched_probe`（gitignored）双场景验证"转向后
  近邻 tile 激活"与"视锥外 tile 不吃预算"。
- 遮挡对齐（同轮）：CPU 遮挡器保留**近→远**提交顺序（最远面深度缓冲
  顺序敏感，"最大优先"是给最近深度 z-buffer 的规则，实测会降低命中率）；
  新增 `--occlusion-budget-ms`（默认 3.0）过载旁路——超预算跳过 compute
  且不传掩码，GPU phase 1 接管，连续旁路 120 帧；`setVisibleTileMask()`
  让遮挡掩码参与流式 V 项（导航时被遮 tile 不消耗预算）。
- 实测：分层墙体 120k 实例，tile 1024/64/16 → 遮挡剔除 0/0/83.3%，
  印证 tile 粒度同时决定遮挡收益与流式粒度（BENCHMARK §16）。
- GPU Hi-Z（第 10 轮，`--gpu-hiz`）：深度 blit → R32F 最大深度金字塔
  （8 级）→ phase 1.5 每 tile 包围矩形 2x2 最大深度测试；10M 稠密场景
  剔 17.4% 实例、帧时 73.1→60.4 ms、金字塔 0.016 ms/帧；稀疏墙体因
  包围矩形含背景像素而剔除 0（BENCHMARK §17）。
- 同轮前置修复：near 平面自适应（`max(0.05, orbitDistance*0.01)`）；
  cull.comp 在 tile-size < 128 时越界读下一 tile（已加 chunk 早退，
  影响所有非 128 倍数 tile 的旧数据可信度）。
- 激活掩码 1024 上限（第 11 轮）：SSBO 与上传按 tileCount 全量化，
  着色器去掉 `tile < 1024` 门控；10M 档流式期间 visible 跟随 active、
  稳定 60 fps（修复前第一帧就画 862 万，9–18 fps）。见 BENCHMARK §18。
- per-tile 遮挡代理（第 13 轮）：FVM 可选 section 12，每 tile 8 个
  ProxyBox（2x2x2 划分）；Hi-Z 逐代理测试，近景墙体 −9% 可见 tile；
  旧文件自动回退 tile AABB。BENCHMARK §20。
- CPU 遮挡已在**第 21 轮整体删除**（`src/gpu/occlusion.*`、`--cpu-occlusion`、
  `--occlusion-res`、`--occlusion-budget-ms`、`FVM_ALLOW_CPU_OCCL`、
  `Pipeline::setExternalTileMask` 与 scheduler 的 mask 入参）。
- 活跃集驱逐（第 21 轮）：`--max-active`（默认 4M，0=关闭）对**离屏且
  3 秒未可见**的 tile 停用；可见 tile 永不驱逐（软上限）。近景 10M：
  active 稳在 4.00M（无上限时 6.58M），深度哈希不变。
- **验证协议**：A/B 正确性用 `--frame-hash` 打印的深度哈希对比，
  不依赖截图（同配置截图有 0.5%~5% 捕获噪声，哈希连跑一致）。
- Hi-Z 审查（第 20 轮）：修 3 个缺陷——矩形 2x2 角采样漏中间 texel（改
  3x3）、相机运动仍用过期金字塔（运动时挂起）、运动脚本相位残差导致
  A/B 相机不一致（相位末吸附）。真实收益 6% 实例/5% 帧时，见 §27。
- 自适应预算（第 17 轮，第 22 轮重调）：draw pass GL_TIME_ELAPSED，
  10.5–13.0 ms 死区 AIMD（上限 8192）。第 22 轮改为最近 8 采样中位数、
  收缩后 8 帧冷却、增长 ×1.10；GPU query 逐 slot 标记已读，避免同一
  结果被消费 8 次；交互钳制按 headroom 自适应 1024–4096，瞬移突发
  最后 15 帧退坡。`[sched]` 增加 actual/gpu/ctrl，详见 BENCHMARK §29。
  `--no-present` 只测吞吐，不能用于调度分析。
- 优化开关与解耦（第 23 轮）：`src/viewer/features.h` 的 X-macro
  `FVM_VIEWER_FEATURES` 是所有开关的唯一来源（enum/默认值/CLI/解析器）；
  `feature_bus.h` 用 `fvm::Signal` 广播 configChanged/frameRendered/
  inputActivity/cameraJump/gpuSample/benchmarkEnd；`budget_controller.*`
  与 `telemetry.*` 是独立模块，帧循环只 emit，不直接驱动子系统。
  新增 `--budget <n>` / `--fixed-budget` / `--adaptive-budget` /
  `--no-eviction` / `--no-telemetry`。详见 BENCHMARK §30。
- LOD 分类（第 19 轮）：`--lod-px` 在 cull 阶段按屏幕像素计数候选；
  10M=100%、310k=0.6%、S1=0%（与 CPU 抽样一致）。基准新增 `vs=`
  真实索引量（10M 287.5M，而非 buf 的 1.04B）。
- LOD 探测（第 18 轮）：`--lod-probe` 输出实例屏幕尺寸分布；10M 默认
  视角 100% <2 px、64.9% <1 px，P0 收益成立（BENCHMARK §25）。
- 模拟操作遥测（第 16 轮）：`--motion-test` 固定时间轴（settle/orbit/
  pitch/zoom/teleport），每 15 帧输出 `[sched]`（active/visible/eff/burst/
  actual/gpu/ctrl）；`tools/analyze_sched_log.py` 做阶段统计、预算反转
  计数与不变量断言。瞬移触发 60 帧突发预算（32768/帧，最后 15 帧退坡），
  第 22 轮后 10M 新视角恢复从 1.44 s 降到 1.10 s（BENCHMARK §23/§29）。
- `--tile-size auto`（第 12 轮）：按 ~8192 tile 目标取 2 的幂（[16,4096]）；
  墙体场景自动 16（7500 tile）、S1 16.6k→16（1041 tile）、10M→1024。
  见 BENCHMARK §19。

### 6.1 第 6 轮新增（埋点宏 + 信号类 + 转换器并行化）

- **profile.h**（`src/core/profile.h`，header-only）：`FVM_SCOPED_TIMER`
  RAII 宏 + 线程安全聚合 registry（count/total/avg/min/max，指针身份键，
  worker 线程可用）+ `beginFrame/endFrame` 帧快照 + `writeFrameLogCsv`
  （union 列头 CSV）+ `dumpToStdout` + `lastFrameZones()`（HUD 实时区
  间耗时）。viewer 帧循环 7 zone（events/camera/occlusion/render/
  cull_poll/hud/swap），新增 `--profile-log <csv>`；converter 8 zone。
- **signals.h**（`src/core/signals.h`，header-only）：轻量 signal/slot，
  RAII Connection（weak_ptr 状态，Signal 消亡后 disconnect 安全）、emit
  快照 + liveness 重查（槽位中途断连不误触发，单线程设计）。接线三处：
  modelLoaded（重算 Statistics 三角形数——修复 HUD 重载后 stale 的
  bug——并清零可见/tile 计数）、conversionFinished（轮询块只发事件，
  刷新+加载移入槽位）、instancePicked（属性打印移入槽位）。
- **转换器并行化**：节点收集（310k）、chunk 归并（instances/properties
  预填充 disjoint 区间）、Morton 编码填充全部 chunk 化并行；排序改
  `tf::Taskflow::sort`（parallel pdqsort）。坑：vendored Taskflow 是
  裁剪版，`taskflow.hpp` 不含 algorithm 头，需显式
  `#include "taskflow/algorithm/sort.hpp"`，否则 LNK2019。输出与串行版
  逐元素同序（join 后按 chunk 序归并），两次运行 cmp 字节级一致。
- 实测：隐藏串行 merge+tile ~110ms → ~44ms；instances 桶 38.4→22.6ms；
  validate 双门禁 PASS。详见 BENCHMARK.md 第 12 节。

### 6.2 第 5 轮（2026-12-04）：glm/ImGui/遮挡剔除

- **glm 引入与数学解耦**：新建 `src/viewer/viewer_common.h`（共享
  perspectiveZO/lookAtRH/flatten/buildFrustum/OrbitCamera，glm 列主序，
  等价性经手算验证）；fvm_viewer 与 fbx_direct 的全部手写矩阵/向量代码
  删除，统一走 glm（vcpkg）。相机构造、事件处理、uniform 上传全量替换。
- **fvm_viewer 生命周期改 unique_ptr**：Pipeline/ProgressiveScheduler/
  PropertyQuery 含 `const fvm::Model&` 引用成员（拷贝/移动赋值被隐式删除），
  HUD 文件加载的模型重建改为 `make_unique` 重建。
- **ImGui HUD**（vendored `third_party/imgui` v1.91.8 core + win32/opengl3
  backends）：Win32 WndProc 子类化（ImGui 先吃输入再转发 OSG，互不干扰），
  `io.WantCaptureMouse/Keyboard` 时跳过 orbit/pick/键控；SimSun 字体
  （`assets/fonts/simsun.ttc` 拷贝至 exe 目录 fonts/，自定义 CJK glyph
  ranges）；右上 UE 风格 Statistics 面板（FPS/p50/Game CPU/Draw submit/
  Triangles/Tiles occlusion or frustum/Draw calls/Cull GPU/GL memory/RSS）；
  左上 Load model 面板（扫描 repoAssets/models、models/external、output 与
  exe 目录全部 .fvm；fbx 条目经 CreateProcessA 起同目录 fbx2fvm 转换、
  帧循环 poll 完成后自动 loadModel；退出时 TerminateProcess 未完成转换）。
  **无参数启动 = 空场景 + 文件面板选模型**（不自动加载）：Pipeline /
  ProgressiveScheduler / PropertyQuery / OcclusionCuller 全部惰性构造，
  loadModel 切换时按依赖顺序重建并把相机重聚焦到新模型；操作器
  （LMB press pick+设 pivot / 围绕 pivot orbit / 滚轮围绕 pivot zoom /
  MMB pan / F 回模型中心 / H 隐藏 / R 恢复 / P 属性）在空场景下安全 no-op，
  加载后正常。PUSH 即拾取：命中点成为 orbit/zoom 中心，未命中回退到上次
  命中点或模型中心（`--pick-test` 共用 `pickAt()`，见 BENCHMARK §31）。
  CLI 拖入 .fbx 仍自动转换打开；`--benchmark` 等需模型的旗标在无模型时
  提前报错。
- **HUD 加载异步化 + shader 缓存**：点 FVM/FBX 只把路径写入 mutex 保护的
  `loadRequestPath`（ImGui 回调内零 GL 操作），帧循环在 `gc->makeCurrent()`
  之后、ImGui 绘制之前的安全点消费并重建 Pipeline——避免在 ImGui 构建帧的
  中途做 GL 操作导致窗口冻结；HUD 显示「正在加载 FVM...」。另外 6 个 shader
  program + uniform locations 提成 `Pipeline::SharedPrograms` 进程级单例，
  只在首次 initialize 编译（~27ms），`release()` 不删共享 program；
  切换模型只剩 buffer upload（~20ms），stress_310k 切换 46→29ms。
- **CPU 软件遮挡剔除落地**（`src/gpu/occlusion.h/.cpp` + `Pipeline::
  setExternalTileMask` + `--cpu-occlusion` / `--occlusion-res WxH` /
  `--orbit-pitch` CLI）：160x90 远深度缓冲、近到远级联、单趟判定即写入、
  掩码直写 tileVisibleSsbo 跳过 GPU phase 1（shader 零改动）。验证期修复
  三个光栅化 bug（空白像素写入门、四边形条带拆分漏盖楔形区、边函数符号
  反转），算法由 `tools/occlusion_unit_test.py` 双盒场景验证。**实测当前
  资产遮挡增益为 0**——根因是 Morton-chunk tile 分桶使 tile AABB 沿深度
  交错/跨层（详见 BENCHMARK 第 11 节与 PARITY_ROADMAP 4.3 落地记录）；
  空间网格分桶列为分桶改进前置项。
- 新工具：`tools/dump_tiles.py`（FVM tile 表 dump/布局分析）、
  `tools/gen_occlusion_scene.py`（分层墙体场景生成）、
  `tools/occlusion_unit_test.py`（遮挡算法 Python 精确副本单元测试）。
- CMake：gpu_core 增 occlusion.cpp；fvm_viewer 增 imgui 源 + third_party/
  imgui include + dwmapi/psapi 链接 + SimSun 字体 POST_BUILD 拷贝；gpu_core
  PUBLIC include vcpkg 根（glm 与 OSG 同树）。

### 6.3 第 4 轮（2026-12-03）遗留记录

- FVM v3 格式（含空间 tile 表 section）、FBX->FVM 转换器（ufbx + Taskflow +
  Morton tiling）、两阶段 GPU 剔除（tile AABB 预处理 + 子块化实例 pass）、
  渐进调度、属性查询、1x1 拾取目标均已实现并接入 viewer。
- 新增 `fbx_direct` 基线渲染器（ufbx 直接解析 -> float32 世界空间烘焙
  24 B/顶点 -> 每实例一条静态 DrawArraysIndirectCommand -> 单次
  glMultiDrawArraysIndirect，无剔除无去重），作为「FBX 原样加载」对照路径；
  与 fvm_viewer 同相机公式、同窗口、同测量窗口。`src/gpu/gl_core` 增加
  `probeGpuMemory`（NVX/ATI 显存探测），`gpu_resources` 增加 `glBufferBytes`
  精确字节统计，两个 viewer 的 summary 均打印。
- **第 4 轮修复「面错乱」（三个叠加根因，全部以数值检验闭环）**：
  1. `tools/gen_test_fbx.py` cube 面表拓扑错误（PolygonVertexIndex 最后一角
     编码 off-by-one + y=+1 面缺失），stress 网格先天破损；
  2. 转换器/fbx_direct 的 ufbx 索引空间误用：属性 `indices[]` 是 corner
     空间，旧代码把 `vertex_indices[corner]`（顶点索引）喂给它，位置取自
     任意 corner；ngon 的 emitted（三角形数）被当索引数截断；
  3. `shaders/instance.vert.glsl` dequantize 分母错误（/32767 应为 /16383），
     几何整体折叠进 AABB 下半区。
  修复后 cube 水密（18 条几何边全 2 次）、有向体积 8.000、multigeom 逐几何
  缩放体积吻合；`tools/check_triangles.py` 作为拓扑回归闸门。
- 四份技术文档（BENCHMARK / ARCHITECTURE / NAVISWORKS_PIPELINE /
  PARITY_ROADMAP）已全部中文化。
- 310k 实例合成 FBX（59.9 MB）约 1.8 s 转换为约 40.6 MB FVM；100% 节点映射
  为实例。ufbx 解析约占 85%。
- viewer 通过 mmap 0.2-0.7 ms 加载 FVM，自持
  `clear -> reset -> tile-cull -> instance-cull -> draw -> swap` 帧循环，
  OSG 仅用于上下文创建与事件。
- 本机 Intel Iris Xe 基准：310k 全可见约 47-109 fps（口径见 BENCHMARK 9.4 /
  10.2）；tile 剔除正确（validate + pick + hide 闸门在 tile 与 legacy 文件
  均通过）但在本 iGPU 净效果为中性偏负；测量协议、结论与已排除假设见
  `docs/BENCHMARK.md` 第 9 节。纯 iGPU 工作流转换时用 `--tile-size 0`。
- direct vs FVM 对照（BENCHMARK 第 10 节）：小资产 FPS 相当（FVM 收益在
  加载 34-278x 与 GL 内存 2x）；stress 310k 上 FVM 全胜——加载 4022x、
  GL 内存 16.9x、RSS 7.9x、FPS 15.8x（naive 路径死于 310k draw commands）。
- `--validate` 是剔除/复位路径的正确性闸门；`--pick-test` 与 hide 单实例
  回归在两个合成场景运行。
- 真实资产：六个外部 FBX（车辆、Mixamo 角色、头部扫描；见
  `assets/models/external/SOURCES.md`）全部转换渲染；ferrari 全闸门通过。
- **第 5 轮补齐**：实例变换完整烘焙已落地——转换器从 `geometry_to_world`
  的 3x3 提取均匀 scale（列长）+ 四元数（列主序 Shepperd 法，round-trip
  误差 2.22e-07），det<0 折叠为负 scale；`--instances` 复刻转换器实例循环。
  fbx_direct 同步 corner 索引修复。
- 已知限制：
  - GL 上下文运行在 Intel iGPU；目标 GPU 数据须在 RTX 2060 / Quadro RTX 6000
    实测——尤其是 tile 剔除结论（BENCHMARK 9.6），Intel 驱动表现出 legacy
    路径没有的每工作组开销。
  - `nvidia-smi` 的 GPU 利用率/显存描述的是 MX550 而非实际渲染设备，报告为
    不可用；Intel 驱动的 GL_ATI_meminfo 对 VBO 分配不敏感，以精确 GL 缓冲
    字节为权威指标。
  - 非均匀缩放（含 shear）未支持：实例记录只有均匀 scale + 四元数，det<0
    折叠为镜像负 scale；蒙皮按 bind pose。
  - 尚无材质支持（bindless 材质表在 backlog）。
  - iGPU 单次基准方差 ±10-15%；采用 BENCHMARK 9.3 的交错 3 次取中位数协议。
  - 后续 P1/P2：mesh conditioning / 几何去重（PARITY_ROADMAP 3.2/3.3）、
    空间网格 tile 分桶（遮挡剔除收益前置）、GPU Hi-Z（4.4）。

## 7. Git workflow

- Remote `origin` = `https://github.com/trianglestrip/MixModelViewer.git`.
- HTTPS push can fail with `send-pack: unexpected disconnect`; fall back to
  SSH: `git push git@github.com:trianglestrip/MixModelViewer.git <branch>`
  (`~/.ssh/id_ed25519` is configured for the `trianglestrip` account).
- Always verify the remote actually contains the commit after pushing
  (`git ls-remote` or the GitHub API), not just that the push command exited 0.
- Do not push without explicit approval from the user.
