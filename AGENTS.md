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

**Premise (hard constraint): 60 fps stable frame rate is the prerequisite for all
features/optimizations. Any change must not regress 60 fps stability; benchmark
comparisons should be made under equal 60-fps-stable conditions (e.g. drawn
triangles/capacity at 60 fps, not just raw uncapped FPS).**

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
  fbx2fvm, fbx_viewer, gl_probe), the minimal OSG DLL set (OpenThreads, osg,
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
- Command layout: `[0..G)` triangles, `[G..2G)` edges, `[2G]` proxy,
  `[2G+1..3G+1)` rescue triangles; `commandCount() = 3G+1` is the exact
  allocation. Never read back more (an oversized `glGetBufferSubData` fails
  with `GL_INVALID_OPERATION` and zeroes the destination).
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
  visible counts agree with the indirect draw commands, that no geometry
  overflows its compact list, and that the edge/proxy/rescue/transparent
  command segments agree with the triangle segment. Run it after any change
  to the cull or reset path.
- Code/comment language: English. User-facing replies: Simplified Chinese.

## 5. User preferences

- Conclusions first, then structured reasoning; tables are welcome.
- Absolute paths in tool calls.
- Verify every build with a real compile; never report uncompiled frameworks as done.
- Long-running downloads/tests must run in background.
- No git push without explicit approval.
- Record durable decisions in this file and in `.workbuddy/memory/`.

## 6. 当前状态与轮次记录

### 6.1 当前状态摘要

- 目标不变：310k FBX 实例、逐实例隐藏/拾取/属性、渐进流式、低 RAM/VRAM。
  现行实现见 `docs/ARCHITECTURE.md`；差距与优先级见 `docs/PARITY_ROADMAP.md`；
  测量证据见 `docs/BENCHMARK.md`。
- 开关默认（`src/viewer/features.h`）：FrustumCulling / HizOcclusion /
  WorkingSetEviction / AdaptiveBudget / JumpBurst / TargetFpsBudget /
  LodProxyDegrade / Hud / Present / AlphaBlend / Ssao / Ibl / CostBudget = 开；
  LodClassification / Telemetry / FrameHash / LodProbe / BackfaceCulling /
  Edges / Msaa = 关（`--backface`、`--edges`、`--msaa` 显式开启）。
  `CliOptions` 另默认 `taaEnabled=true`、`mrtEnabled=true`、`offscreenTargets=true`、
  `env="studio"`（IBL 环境图 + 天空背景；`--env none` 回退到旧的程序化 SH +
  纯色背景；`--no-taa`/`--no-ssao`/`--no-ibl`/`--no-alpha-blend`/`--no-cost-budget`
  回退；TAA 开启时 MSAA 被禁用）。
  参数默认：`lodProxyPx=50.0`、`maxActive=4,000,000`、`targetFps=60`、`lodPx=0`、
  `msaaSamples=8`、`ssaoRadius=0.6`。
- 已落地 P0：PBR（GGX+ACES+gamma，aa8dd7a，轮次未标）、逐实例颜色（第 7 轮）、
  Hi-Z（第 10/15/20 轮）+ per-tile 代理盒（第 13 轮）、第 26 轮 V 项遮挡回流
  （排序提示，两趟遍历）、第 27 轮交互期 LOD 代理降载、第 33 轮着色加边
  （section 13 + 独立 LINES pass，`--edges`）。
- 已落地 P1：物理 Cell 分桶（第 7 轮）、几何去重（第 8 轮）、网格整形/自动
  背面剔除（第 7 轮）、属性 blob tile 序（第 8 轮）、P=f(D,A,V) 调度
  （第 7 轮）、活跃集驱逐（第 21 轮）、feature bus 解耦（第 23 轮）、
  target fps 默认 60 死区换算（第 25 轮）、显示模式（第 35 轮）、
  多选/隔离（第 36 轮）、精确像素框选（第 69 轮）、SSAO（第 37 轮）、
  纹理/材质管线（第 67/80 轮 + zlib 压缩 §92）、排序透明（第 42/65 轮）、
  雾与剖切（第 66 轮）、IBL/镜面 AA（第 90/91 轮）、场景图显式
  `node_chain` 层次 + 子树 S/H/Iso（TODO (4)）。
- 当前基线（2026-12-15 实测）：门禁 **24/24 PASS**（2 项资产缺失 SKIP），frame-hash
  `0x38b05ac9dc80f813`（stress_310k，offscreen `--all-tiles` 路径）。BENCHMARK §141
  （AGENTS 第 135 轮）记录的 `0x2f88a210eb70b5ab` 已失效：§142（第 136 轮）修好
  `--all-tiles` 不再被实例上限控制器覆盖后，门禁回到全量激活路径，哈希复归
  `0x38b05ac9dc80f813`（TAA 门禁同值）。
  本机 GPU 实测为 MX550 2 GB（与 §2 环境表一致；README/TODO 的 RTX 2060 SUPER 为上游作者机器）。
  模型集已按系列只保留最大模型（README）。
- 开放差距（top）：纹理仅 base-color/UV0（无 ASTC，转换侧未做 BC 编码）；
  单几何内部 submesh 分片未做；场景图更丰富层级元数据；预测性 IO/out-of-core；
  >512 透明排序与救援段排序。详见 `docs/TODO_REMAINING.md`。
  （S1 整模全览与 cap-rotate 已关闭，见第 82 轮。）
- **决策（2026-12-13）：交互期允许降低显示量、允许分帧渲染**（用户明确要求）。
  这是“无限大场景”的前提：鼠标拖拽/旋转期间可以只画代理盒、降低分辨率或隔帧渲染，
  静止后恢复全细节。落地方式：交互代理阈值默认 50 px（第 128 轮 2 px → 32 px，
  第 129 轮六模型矩阵后 32 → 50 px），只在运动期间生效，
  静止画面不受影响（`BENCHMARK §136`）。
- **决策（2026-12-08，2026-12-10 复核确认，2026-12-13 再次确认）：不采用 LOD**
  （用户明确要求）。2026-12-13 在给出“S1 整体视角全量内容 49–50 fps、唯一路径是
  LOD/cluster”的证据后，用户再次选择维持现状（60fps + 显示 56–112k/140k）。
  因此“大场景恒定 60fps 且显示全部内容”的目标以“60fps 保持、内容按预算渐进”
  为最终形态，不再追求 LOD。
  1M 等超预算场景通过**调度成本上限 + 渐进激活**保持 60fps：只激活当前 GPU
  预算能承受的面片，剩余面片随预算增长逐步出现；不做代理盒/低模替换，静止
  图像不因距离降精度。
  - 复核结论（§57 顶点吞吐优化后）：几何受限的求解方向**不是**降三角形数，
    而是降低每个三角形的顶点成本（索引去重，实测 +34%~+50%）。LOD 与
    "静止图像不降精度"的产品要求直接冲突，故再次否决；`--lod-px` 仅保留为
    诊断/交互期降载开关，不作为画质路径。
  - 因此"减少三角形"的路线只剩 GPU 侧剔除（不在 CPU 侧做几何简化和距离切换）。
- **决策（2026-12-10）：不采用 mesh shader，也不启动 compute 侧 meshlet 聚类
  剔除**（用户明确"不做"）。理由与边界：
  - 平台：OpenGL 下 `GL_EXT_mesh_shader` 未在任何 Windows 驱动暴露（本机
    `gl_probe` 实测：`GL_NV_mesh_shader` yes / `GL_EXT_mesh_shader` no），
    走 NV 私有扩展等于锁死 N 卡，且必须长期双维护经典管线回退。
  - 收益已部分兑现：mesh shader 的"顶点去重"已由索引去重拿到（§57，
    +34%~+50%）；"跳过 IA"对本渲染器无意义（不透明已是 1 次 MDI，
    `drawMs` 0.048 ms）。只剩 meshlet 级剔除，属视角相关，S1 全身视角收益小。
  - 因此**不新增** meshlet/cluster 数据结构、不改动 cull→draw 的间接绘制通道、
    不引入 `glDrawMeshTasksNV` 或相关着色器。`bin/shaders/*` 维持
    `#version 460 core` + 现有 compute/MDI 体系。
  - 几何吞吐的既有成果保持：索引去重默认开启（`--no-index-dedup` 可回退），
    S1_Combined 56.9 fps / p50 19.3 ms（§57.8）。后续优化转向其他方向。
- 操作约定：
  - 构建命令见 §2；改 C++ 后必须真实编译 Release。
  - 一键门禁：`python tools/run_gates.py`（validate 三模型 + isolate-test +
    ssao-test + pick-test 命中且相机零漂移 + frame-hash 确定性，任一失败退出码
    非 0）。pick-test 现要求 `encoded>0` 且 `hit`，miss 会 FAIL（§53.2）。
    `--validate` / `--pick-test` / `--isolate-test` / `--ssao-test` 也以退出码
    报告 PASS/FAIL，脚本可直接依赖。
  - FVM 读取器改动后另跑 `python tools/fvm_bounds_test.py`：3 个 uint64/uint32
    回绕畸形用例必须全部被 `Model::open()` 拒绝（§53.1）。
  - 剔除/复位/调度改动后跑
    `fvm_viewer.exe <model>.fvm --validate --benchmark 6 --all-tiles`
    （stress_310k 与 occlusion_walls_proxy），要求 cull-outputs + hide-instance
    双 PASS；validate 会先排空激活再建基线。
  - A/B 正确性用 `--frame-hash --benchmark 4 --all-tiles` 比深度哈希，
    不依赖截图；渐进激活的哈希不可逐位比较。
  - `--no-present` 只测吞吐，不能用于调度/一致性分析。
  - 代码/注释英语，文档/回复简体中文；不 push（§7）；持久决策记录到本文件
    与 `.workbuddy/memory/`（§5）。

### 6.2 轮次记录

- 第 1–2 轮：FVM v3、mmap 零拷贝、8 槽 fence 环、1x1 拾取、两阶段剔除骨架
  （`BENCHMARK §1–§8`）。
- 第 3 轮：空间 tile + tile AABB 表（`BENCHMARK §9`）。
- 第 4 轮：`fbx_direct` 基线 + 面错乱三根因修复（`BENCHMARK §10/§6.4`）。
- 第 5 轮：glm/ImGui HUD；CPU 软件遮挡（后删除）（`BENCHMARK §11`）。
- 第 6 轮：profile/signals + Taskflow 转换并行（`BENCHMARK §12`）。
- 第 7 轮：物理 Cell 分桶、网格整形、逐实例颜色、随视点调度
  （`BENCHMARK §13/§14`）。
- 第 8 轮：几何去重、属性重排、交互永不隐藏几何（`BENCHMARK §15`）。
- 第 9 轮：遮挡过载旁路与 mask 调度（CPU 路径已删）（`BENCHMARK §16`）。
- 第 10 轮：GPU Hi-Z 最大深度金字塔（`BENCHMARK §17`）。
- 第 11 轮：激活掩码 1024 上限修复（`BENCHMARK §18`）。
- 第 12 轮：`--tile-size auto`（`BENCHMARK §19`）。
- 第 13 轮：per-tile 遮挡代理盒；发现 CPU 遮挡过度剔除（`BENCHMARK §20`）。
- 第 14 轮：精简资产集 + 深度哈希验证协议（`BENCHMARK §21`）。
- 第 15 轮：Hi-Z 默认开启、CPU 遮挡强制停用（`BENCHMARK §22`）。
- 第 16 轮：`--motion-test` 调度遥测（`BENCHMARK §23`）。
- 第 17 轮：GPU-draw 时间驱动的 AIMD 预算（`BENCHMARK §24`）。
- 第 18 轮：LOD 可行性探测（`BENCHMARK §25`）。
- 第 19 轮：GPU 侧 LOD 分类 + `vs=` 真实索引量（`BENCHMARK §26`）。
- 第 20 轮：Hi-Z 三缺陷修正：3x3 采样、运动挂起、相位吸附
  （`BENCHMARK §27`）。
- 第 21 轮：删除 CPU 遮挡整条链路 + 活跃集驱逐（`BENCHMARK §28`）。
- 第 22 轮：预算中位数/冷却/自适应钳制（`BENCHMARK §29`）。
- 第 23 轮：features.h X-macro、feature bus、BudgetController/Telemetry 解耦
  （`BENCHMARK §30`）。
- 第 24 轮：显示/调度差距专项审阅；PUSH 即拾取文档化
  （`PARITY_ROADMAP §1/§2`；`BENCHMARK §31`）。
- 第 25 轮：target fps 默认 60，GPU-draw 死区按 1000/fps 换算
  （`BENCHMARK §32`）。
- 第 26 轮：Hi-Z tileVisible 8 槽回流调度，遮挡只排序不丢弃
  （`BENCHMARK §33`）。
- 第 27 轮：交互期 LOD 代理降载；修复 legacy 激活 SSBO 尺寸
  （`BENCHMARK §34`）。
- 第 28 轮：空间 AABB 全链修复——tile/代理/Morton 分桶改用变换后
  局部 AABB（IFC 资产局部系远离对象原点，旧 `t±半对角` 导致近距
  整 tile 误剔="靠近没显示"）；viewer 实例视锥改为真实世界包围球；
  几何记录在 cull 程序改绑 binding 7（5 是 tile 表）；重转 11 个
  IFC 资产并刷新哈希（`BENCHMARK §35`）。持久决策：世界包围一律用
  `expandInstanceAabb`，不得假设几何以实例原点为中心。
- 第 32 轮：S1_CurtainWall"缺构件"分析——转换完整（5,738/5,738，
  failed=0）、剔除零差异；真正原因是 46% 实例为 alpha=0.5 玻璃，
  无排序近似混合在近黑背景上变暗斑。默认改为不透明渲染
  （`--alpha-blend` 恢复近似混合），深度哈希不变（`BENCHMARK §39`）。
  排序透明仍为 P2。
- 第 31 轮：正反面/显示完整性——审计证实闭合实体朝向正确（Dordrecht
  1,110 个闭合网格 0 个朝内；初版"1,282 朝内"是度量缺陷：开放面片
  的符号体积与原点相关），真正缺面来源是**单面片**（树/地形/路面，
  Dordrecht 6,295 个开放网格）+ 默认背面剔除：开关剔除差 5.6% 像素。
  修复：背面剔除默认关（`--backface` 显式开启，双侧渲染零性能差）；
  转换器对闭合网格做朝外定向（流形检查：每条边恰好 2 次 + 符号体积）；
  修复管网生成器封盖 FBX 索引编码（每盖 8 个退化三角、管道开口）。
  全部基线哈希随默认值刷新（MODEL_CATALOG，`BENCHMARK §38`）。
- 第 30 轮：新增地下管网测试资产：Dordrecht_Underground（真实 IFC 4.3
  城市 + KLIC 地下管线）与 `tools/gen_pipe_network_fbx.py` 合成的
  359k/1.08M 实例分层管网；均 60 fps、validate PASS（MODEL_CATALOG）。
  修复 LOD 代理 px 估计：只用 `inst.scale` 会把几何局部系远离原点
  的资产全部判成 <2 px，交互期整城变代理盒再恢复="疯狂闪动"；改用
  真实包围球半径投影 `2*radius*pixelScale/d`，Dordrecht 交互代理数
  7029→747（`BENCHMARK §37`）。MODEL_CATALOG 同时给出精简后的
  推荐核心测试集（单专业 S1 文件重复度高，不必每轮复测）。
- 第 29 轮：交互手感——**左键按下即拾取并设轨道中心**（按下位置对应
  表面点，`pivot` 与 `focus` 解耦，视角不动），拖拽绕按下点旋转、
  手势期间中心恒定；**点击（按下+抬起、位移 ≤3 px）才提交选中高亮/
  属性**（用按下时的拾取结果）。旧实现 eye 不动但 focus 移动，画面会
  瞬转点击点；轨道旋转绕 pivot 刚体旋转（pivot==focus 时与旧参数化
  逐位等价）；滚轮改为光标位置缩放（`zoomAt`，上滚=拉近）；pan 同步
  平移 pivot（`BENCHMARK §36`）。`--pick-test` 增加 eye-drift/view-drift
  门禁（全零）。拖拽跳闪修复：`orbit()` 曾用 `forward()`（视线）重建
  yaw/pitch，而参数化存的是 eye−focus 偏移方向，导致每事件 pitch
  取反/相机翻边——统一用偏移方向；`FVM_INPUT_DEBUG=1` 可打输入/
  相机日志。转换完整性审计：15 个 FVM 结构/属性/颜色/瓦片全 PASS。
- 第 33 轮：P0 着色加边。FVM 新增可选 section 13（`uint32` 顶点索引对，
  按几何拼接；区间存 `GeometryEntry.pad0/pad1`，旧文件 0/0 视为无边）。
  转换器按位置邻接抽边：边界(1 次)/非流形(>2 次)/折痕(夹角>30°)，光滑
  内部边丢弃（不显示三角对角线）。GPU 命令布局改为 `[0..G)` 三角形、
  `[G..2G)` 边、`[2G]` 代理盒；cull 对边命令同样 `atomicMax`；主 MDI 后
  追加 `GL_LINES`（独立 edgeVao，`baseVertex` 抬升局部索引，深度写入关、
  polygon-offset-line）。`Edges` 默认关，`--edges` 开启；深度哈希不变
  （stress `0xd5f9527e…`、管网 `0x694e257b…`），run_gates 5/5
  （`BENCHMARK §40`）。stress_310k 与 pipe_network_359k 已用新转换器
  重转（现含 section 12/13）。
- 第 34 轮：P0 MSAA。`--msaa` 在 traits 请求 samples（默认 8，
  `--msaa-samples` 覆盖），realize 后查 `GL_SAMPLES` 打印实际值；驱动
  在 swap 时 resolve，无额外 pass。MSAA 活跃时自动关闭 Hi-Z 与
  `--frame-hash`：GL 4.6 的 MS→单采样深度 blit 实测可用，但 resolve
  样本由实现决定，stress_310k 多剔 1 tile（max 深度不再保守，属于第 20
  轮修过的空洞类风险），故不启用；frame-hash 的多采样深度读取不可逐位
  比较。实测 stress 8x 仍 60.4 fps，1M 管网因 Hi-Z 关闭降至 41.5 fps；
  run_gates 5/5 不变（`BENCHMARK §41`）。
- 第 35 轮：P1 显示模式。`gpu::DisplayMode`（Shaded/Wireframe/Mono）：
  线框用 `glPolygonMode(GL_FRONT_AND_BACK, GL_LINE)` 包住主 pass（深度
  语义不变，跳过特征边叠加）；单色在 frag 用 `uMono` 把 albedo 换成中性
  灰、保留 PBR；`--display shaded|edges|wireframe|mono`，HUD 增设单选 +
  Feature edges 复选框。四种模式均 60 fps（`BENCHMARK §42`）。
- 第 36 轮：P1 多选/隔离。选择状态升级为 per-instance uint 掩码
  （`selectionSsbo`，binding 11），仅在变化时整块上传；fragment 按
  `vInstanceId` 做 tint（`uSelectedId` 移除），cull 新增 `uIsolate`
  丢弃非选中实例。交互：点击替换、Ctrl+点击切换、`I` 隔离、`C` 清空、
  `H` 隐藏全部选中；模型加载清空掩码。新增 `--isolate-test` 门禁
  （全选=基线、单选≤1），`run_gates.py` 6/6（`BENCHMARK §43`）。
- 第 37 轮：P1 SSAO。`ssao.comp.glsl` 从深度拷贝重建世界坐标与法线，
  8 样本半球遮蔽写 R8；`ssao_quad` 全屏三角形用 `DST_COLOR/ZERO` 乘到
  帧缓冲（无离屏颜色目标）。`captureDepth` 与 Hi-Z 共用深度目标；世界
  半径 `r*pixelScale/d` 换算像素（3–96），近强远淡；MSAA 下自动关闭。
  `--ssao` / `--ssao-radius`（默认 0.6）；`--ssao-test` 读回 AO 纹理
  断言非平凡（stress min/mean/max=0.878/0.993/1.000），`run_gates.py`
  7/7（`BENCHMARK §44`）。
- 第 38 轮：P2 背景/主光控制。清屏色 `--bg <r> <g> <b>`；PBR 主光方向
  `--light-dir` 与强度 `--light-intensity` 改成 uniform（默认 0.45 0.8 0.35
  / 2.6，逐位复现旧画面）；HUD 加背景取色器与光强滑杆。纯颜色改动，
  深度哈希与门禁 7/7 不变（`BENCHMARK §45`）。

- 第 39 轮：rebase 合并 + stash WIP 恢复。origin/main 的 FVM 13–16 段
  （边范围/边索引/三角色范围/三角色）与本地 3ece769 的单段边格式合并：
  scene nodes 改为 section 17；GeometryBuild 同时保留 triColors/edges；
  converter 采用 piece 管线（材质拆分、`--split-tris` 八叉树拆分、
  scene nodes、`node_path` 属性），edges 由 finalizeMesh 按位置邻接
  计算后写入 ranges。GPU 侧保留 chunked 实例池 + bindless（可选，
  缺失时回退 page-table SSBO）与 TAA/MRT。修复两处合并回归：
  `reset.comp.glsl` 的 binding 11 EdgeCommands 与 selection SSBO 别名
  （isolate-test all-selected 少选）；initialize 的 deferred-command
  清零导致主 draw 空 MDI（eager upload 下应保留命令）。基线：
  run_gates 7/7、frame-hash `0xbd2e4a53a1eed5a6`、310k/359k/120k
  60.2–60.3 fps；新格式 `--edges` 60.2 fps；1M 54–57 fps 记录为
  开放项（`BENCHMARK §47`）。持久决策：FVM 段号 13–16 不变、scene
  nodes=17；reset 不得声明 binding 11；eager upload 不得清零 command。

- 第 40 轮：调度 sustained cost cap（不采用 LOD）。`ProgressiveScheduler::
  setActiveCostCap` 新增 active-set 成本上限（instance-equivalent），激活遍历
  在 `activeCost + tileCost > cap` 时停止；`_activeCost` 随 off-screen 驱逐
  递减。Viewer 默认开启（`--cost-cap`），`--no-cost-cap` 回退，`--all-tiles`
  全量参考关闭；cap 由 BudgetController 的 GPU-draw 死区驱动（初始 25%，
  低于 10.5ms 时 ×1.03/帧，高于 13.0ms 时冻结在当前 activeCost，不回退已
  显示面片）。1M：55.9 → 60.2 fps，p95 50.2 → 17.5 ms；60fps 下 745k/1.077M
  active、25.5M/32.5M tris（78.5%）。310k/359k 无回归；gates 7/7、hash
  `0xbd2e4a53a1eed5a6`（`BENCHMARK §48`）。持久决策：不采用 LOD；超预算
  场景用调度 cap，不用代理盒/低模。

- 第 41 轮：非调度优化——per-instance attribute gather。cull 后新增
  `gather.comp.glsl`：按 compact-list slot 把可见实例复制到 48 B gather
  缓冲（`slotToGeom` 4 B/instance 映射 slot→geometry，chunk/page-table 解
  引用复用 bindless）；draw 用 divisor=1 的实例属性读取（`iQ/iT/iScale/
  iGeomId/iInstanceIndex/iPropertyId/iTileId`），主/边命令
  `baseInstance=geomOffset[g]`，pick 单独复制命令并保持 `baseInstance=g`
  （旧 compact-list 路径），proxy 旧路径。顶点阶段不再每顶点读 compact
  list/page table/instance。1M 全量：55.9 → 60.3 fps，p95 50.2 → 18.1 ms，
  默认 cap 达到 total（1.0776M active、32.5M tris）；310k/359k 60.2–60.3。
  VRAM +52 B/instance（1M gl-buffer 66.1→119.6 MB）。gates 7/7、hash
  `0xbd2e4a53a1eed5a6` 不变（`BENCHMARK §49`）。cap 阈值改用 frame target
  （16.7 ms 的 98%/90%），全量能跑 60 时不再提前冻结。

- 第 42 轮：相机极点跳变三修 + 透明两趟绘制（2026-12-09）。极点：
  focus 重投影删除（`5cc83b8`）、钳制后 focus 不再漂移 + fit 距离钳制 5x
  （`c6a2c05`）、对仰角增量钳制消除 asin 跨极点 yaw+π 翻转（`e855a07`；
  真机 176 事件记录 yaw 步进 0、pivot 屏幕漂移 0.02px）。透明：ferrari 三层
  alpha 齐全（9/51 几何透明）但被渲染端丢弃——`AlphaBlend` 默认关、材质色
  整体覆盖实例色、片段忽略三色/贴图 alpha。现上传分类透明几何，两趟绘制
  （不透明深度写开 → 透明远到近 blend 且深度写关），alpha=实例×材质×三色×
  贴图连乘；`AlphaBlend` 默认开，`--no-alpha-blend` 逐位恢复旧路径
  （ferrari depth `0xb1ed120349194786`）；默认 ferrari depth
  `0xd682b5546839de6a`、color `0x1fd47975257d1f2a`；stress 全不透明哈希不变
  （`BENCHMARK §51`）。持久决策：透明按几何分类 + 每几何排序（逐实例排序
  仍为开放项）；无透明几何模型必须走旧单趟路径保哈希。

- 第 43 轮：双路深审修复 + 大模型测试集（2026-12-09，`BENCHMARK §52`）。
  确认并修复：实例色 tile 内错位（同步置换；重转 ferrari 逐几何 α 对齐，
  官方 `ferrari.fvm` 已替换，双哈希与 §51 一致）、三色 GPU 路径未接线
  （上传+uniform+绑定；alpha 优先级三色 > 实例×材质，防同源平方化）、
  rescue/透明趟绑定被冲掉（`bindDrawState`）、gather 在 retest 前、
  retest 全可见短路下重复追加越界（`render` 内重算守卫）、槽化/驱逐后
  gather 不重建（`rebuildGatherBuffers`）、`destroy()` 漏删 gather、
  Mono albedo 未设置、TAA/pick 状态不恢复、离屏 FBO 查错目标、
  captureDepth MSAA 门控、setVisible 页表翻译+覆盖回放、纹理逐出页表
  哨兵/回滚、退化阈值量纲、`--split-tris` 递归+材质继承、header 包围盒
  ±inf 初值、转换器空指针、热切换失败回滚、空场景退出守卫、异步转换
  退出码、框选 Y 镜像、`frameTimes` 上限、`Model::close` 场景指针。
  大模型：真实 4 个（Oulu 单体楼/Sponza CC0/Bunny/HITOS IFC 中转）+
  合成 3 个百万级（城市 241 万三角、机械 80 万、地形 209 万），全部
  validate PASS，落 `assets/output/big/`，生成器 `tools/gen_big_models_fbx.py`。
  删 `bin/` 4 个 IFC 测试 FVM（46 MB）。延期项见 `TODO_REMAINING` 深审行。

- 第 44 轮：索引去重（顶点吞吐）+ GL 4.6 审计（`BENCHMARK §57`）。
  在 §56 的 Hi-Z 构建侧门控之后，纠正了"1452 draw call 是瓶颈"的误判——S1 的
  `drawMs` 仅 0.048 ms。分辨率扫描证明 S1 是几何受限（720p/360p/180p 帧率
  不变），吞吐恒定 2.0–2.5 Gtri/s ≈ 顶点上限。根因：FVM 角点流完全展开
  （索引恒为 0..N-1，后变换顶点缓存零命中），实测去重空间 44–67%。
  转换器新增 `dedupIndices()`，按量化后的 (int16 pos, oct-int8 normal,
  float2 uv) 合并顶点并重映射索引与边索引；默认开启，`--no-index-dedup`
  回退。因合并顶点持有与原展开顶点完全相同的值，光栅化结果逐位一致。
  实测（同源双跑）：stress_310k 209.6→281.9 fps（hash 不变）、
  pipe_network_1m 54.5→76.5 fps（hash 不变）、S1_Combined 同 FBX 双子
  38.0→56.9 fps / p50 29.1→19.3 ms / 文件 448→331 MB（hash 不变）。
  替换资产：`stress_310k`、`pipe_network_1m`、`S1_Combined`（原件备份在
  `build/verify/asset_backup/`）。`run_gates.py` 8/8 PASS，frame-hash
  `0xbd2e4a53a1eed5a6` 与 TAA `0xb30498aa1713d8fe` 未变。
  GL 4.6 审计（`BENCHMARK §57.7`）：4.6 面已基本吃满（bindless、
  MDI、compute、`gl_BaseInstance`、持久映射缓冲区、MRT 逐附件混合），
  剩余未用项（`glMultiDrawElementsIndirectCount`、`gl_DrawID`、
  `glClipControl`、DSA、`glTextureView`、`glInvalidateFramebuffer`）
  均为个位数百分比或纯架构性，实测收益来自数据路径而非 API 版本。

- 第 45 轮：调度口径纠正 + 成本加权预算转默认 + tile 粒度研究
  （2026-12-10，`BENCHMARK §58`）。
  - 口径：§55 的 22 模型表全部跑在 `--all-tiles` 下，该路径 `setMaxActive(0)`
    且 `costBudget=0`，**调度器完全旁路**，不代表交互路径；调度相关的对比必须
    去掉 `--all-tiles` 才有意义。
  - `--cost-budget`（tile 成本=三角形数而非实例数）一直默认 `false`，
    实测改为默认开启后：stress_10m 75.6→108.3 fps（+43%）、pipe_network_1m
    88.5→103.2（+17%）、S1_Combined 55.4→58.7（+6%）、359k +5%、310k +2%、
    Hospital_mech 持平。**质量校验**：两口径 `drawn=` 一致（S1 59912534 相同、
    1M 32547672 相同、10M 14.08M→14.13M 略多），确认不是少画换帧率。
    已改为默认，新增 `--no-cost-budget` 回退；`run_gates` 8/8，frame-hash
    `0xbd2e4a53a1eed5a6` 与 TAA `0xb30498aa1713d8fe` 不变。
  - tile 粒度（同一 FBX 重转 `--tile-size`）：stress_10m 2048/1024/512 →
    101.9 / 108.6 / **139.1 fps**（p50 6.50/3.55/2.61 ms）；S1 137/274/548 tiles
    → 58.8 / 60.7 / 61.3 fps。结论：**粒度只在"激活受限"时有效，吞吐受限的
    模型只有 +4%**；代价是 tile 数翻倍带来的 cull 循环与内存。
  - 遗留（未做，按性价比）：①子 tile 激活（按成本比例激活部分 tile）
    ②成本上限 `break`→`continue` 填满被浪费的预算 ③单位统一（`budgetFor()` 是
    实例成本 1024–8192，而成本上限是三角形数，两套单位混用是当前最不干净的点）
    ④收缩方向改用 p90 / 4 样本窗（现在中位数 8 样本 + 8 帧冷却滞后十余帧）
    ⑤预测预取（`prefetchedTiles` 长期 0–8，收益最低）。
  - 备注：`costBudget` 目前是 `main.cpp` 的独立 bool，**不在
    `FVM_VIEWER_FEATURES` X-macro 表内**，与"优化项开关化"的约定不一致，属待清理项。
  - 尾部：调度全开后 10M/1M 的 p95 仍 40–45 ms，`swap` 占 40–92%
    （pbuffer `swapBuffers` 强制同步），调度压不掉 Present。

- 第 46 轮：文件级解耦第一批（2026-12-10，`BENCHMARK §59`）。`main.cpp`
  拆出 `cli_options`（选项结构体+解析，main 用引用别名保持主体不变）、
  `model_stats.h`（统计头文件内联）、`viewer_util`（RSS/属性打印/文件扫描/
  转换任务/usage，文本逐字节核对）；`gpu_resources` VAO 属性设置抽
  `setupModelVertexAttribs/setupGatherVertexAttribs` 四处共用；`pipeline`
  绑定抽 `bindDrawBuffers()`、uniform 解析表驱动。门禁 14/14、帧哈希不变；
  ferrari 颜色哈希变化经 stash 回退对照证明来自上游合入（e5d2e70 基线
  同为 `0x4774e9f49cd50a37`），非本轮回归。下一批：HUD 绘制块与生命周期
  lambda 抽 app 方法（需显式上下文结构体），单独一轮。

- 第 47 轮：文件级解耦第二批（2026-12-10，`BENCHMARK §60`）。查看器
  `ViewerApp`（继承 `CliOptions`、字段同名）+ 五个域 TU（生命周期/选择/
  输入/HUD/测试），`main.cpp` 3400→1268 行只剩初始化与循环骨架；转换器
  网格阶段独立 `converter_mesh.cpp`（重转 ferrari 哈希逐位一致）；
  `pipeline.cpp` 按方法组拆 cull/readback/effects/residency 四 TU +
  `pipeline_internal.h` 共享助手，uniform 拷贝表驱动。门禁 14/14、
  帧哈希不变、窗口冒烟 HUD 存活干净退出。解耦主体完成；剩余仅
  `pipeline.cpp` render()/cull() 本身的内部结构（单函数长方法，非文件级问题）。

- 第 48 轮：render()/cull() 区段拆分收尾（2026-12-10，`BENCHMARK §61`）。
  render 绘制区段（triangle runs/edges/proxy/rescue/transparent）抽到
  `pipeline_draw.cpp`，帧头驻留准备抽 `ensureFrameResidency`，cull 的
  Phase 1 抽 `cullTilePhase`，MRT 混合抽共享 `sceneBlendFunc`，bindless
  常驻对移入 `pipeline_internal.h`；`pipeline.cpp` 4882→1148 行。门禁
  14/14、stress/ferrari 哈希与 e5d2e70 基线一致。文件级解耦全部完成。

- 第 49 轮：Signal/slot 事件解耦（2026-12-10，`BENCHMARK §62`）。新增
  `selectionChanged` / `instanceVisibilityChanged` / `modelLoadRequested`
  三信号，全部订阅收敛到 `ViewerApp::connectSlots()`；`loadModel` 瘦身为纯
  生命周期，后置工作（统计/cull 状态/预算复位/相机重拟合/选择复位）全走
  modelLoaded 槽；选择/输入/HUD 只 emit 不再直调管线上传/可见性/加载队列。
  门禁 14/14；无头 `--switch-to` 端到端验证信号链（loaded + 8535 帧）。

- 第 50 轮：`fbx_direct` 更名 `fbx_viewer` + UI 默认开启（2026-12-10，
  `BENCHMARK §62–64`）。目标/文件/日志/窗口标题与 `fvm_viewer` 对齐；
  无参启动不再自动弹对话框，改为 ImGui 面板 “Open FBX...” 按钮（默认开，
  `--no-ui` 关），O 键同入口重载。顺带修复基线显示三缺：顶点包围盒取景、
  PBR uniform 设置、direct.vert 接口与零选择掩码绑定 + Optimus 导出。
  截图验证：空启动面板+按钮、ferrari 渲染正常、按钮点击弹对话框可取消。

- 第 51 轮：fbx_viewer 材质色/重载清除/包围盒取景 + bunny 替换
  （2026-12-10，`BENCHMARK §65`）。逐面基础色随顶点烘焙（与转换器同源
  约定）；重载先清旧烘焙数据与边界；相机改 `fitViewDistance` 整模入画。
  `assets/models/stanford-bunny.fbx` 原为 82,916 B 截断残文件（ufbx 拒绝），
  已用上游 8 MB 完整版替换。截图：ferrari 红色完整入画；对话框选中
  bunny 载入切换无残留。

- 第 52 轮：fbx_viewer 操作器对齐 fvm_viewer（2026-12-10，`BENCHMARK §66`）。
  共用同一 `OrbitCamera` 语义：左键按下在焦点平面设枢轴（无拾取时以
  光标射线交点代替）、中键拖拽平移、滚轮光标锚点缩放（`zoomAt` 取代
  中心 `zoom`）；补显式 Win32 消息泵。真实光标拖拽/滚轮截图验证视角
  绕按下点旋转并向光标放大。

- 第 53 轮：fbx_viewer 材质参数 + 加载提示（2026-12-10，`BENCHMARK §67`）。
  逐面不透明度/粗糙度/金属度随顶点烘焙（与转换器同源约定），透明时开
  混合；共享 shader 以 varying 传参（GPU 路径恒等转发，门禁哈希不变）；
  对话框载入前先画一帧 “Loading...” 再同步解析。截图验证 ferrari
  半透明挡风玻璃与整模取景。

- 第 54 轮：models 目录扁平化与小件清理（2026-12-10，`BENCHMARK §68`）。
  实测确认 lucy.fbx 与旧 bunny 均为中途截断的残文件（ufbx 拒绝加载），
  非渲染回归；删除截断/小件（lucy/test10/f50/head-69/mixamo/samba/warrior），
  ferrari 与两个 stress 源文件上移至 `assets/models/` 根目录，
  `gen/occlusion_walls.fbx` 并入根目录，external/ 只留 IFC 大集与文档。

- 第 55 轮：结构审计后的复用/解耦（2026-12-10，`BENCHMARK §69`）。
  纯搬移：`ProgressiveScheduler`/`PickTarget`/`PropertyQuery` 各自成文件
  （`pipeline.h` 1124→851 行）。复用头：`frame_stats.h`、`core/hash.h`
  （FNV-1a）、`core/frustum.h`、`core/instance_math.h`、`core/ufbx_mesh_util.h`。
  构建目标：`gl_core`/`viewer_math`/`imgui_core`/`ufbx_lib`；`fbx_viewer`
  不再链 `gpu_core`。`viewer/imgui_host` 统一 ImGui+Win32 宿主与窗口 traits。
  长函数：`runHeadlessTests` 每门禁一函数、`drawHud` 分面板、
  `gpu_resources::upload` 分五段、`ViewerApp::initialize/run`、
  `fbx_bake.{h,cpp}`、`converter_tile.cpp::buildTiles`。
  API：删除 `Pipeline::buffers()`（改 `MemoryReport`）；`--cost-budget`
  进 X-macro。验证：门禁 14/14、stress 帧哈希不变、ferrari 重转
  SHA-256 逐字节一致、窗口探针通过。
  后续（CodeGraph 复核）：`converter_instances.cpp`、`initialize()` 8 阶段方法、
  `pipeline_textures.cpp`、`gpu_upload.cpp`、HUD 面板函数化、无用 include 清理。

- 第 56 轮：调度小步优化（2026-12-10，`BENCHMARK §70`）。cost cap 遍历由
  `break` 改 `continue`（放不下的 tile 跳过，继续填满预算）；收缩判定改用
  最近 4 个 GPU 样本的 p90（生长仍用 8 样本中位数）。1M 合成资产 A/B：
  active 416,320 → 428,608（+3.0%），fps 持平；离屏
  （stress_310k/hitos/city）无系统性回归，门禁 14/14、帧哈希不变。

- 第 57 轮：透明几何绘制合并（2026-12-10，`BENCHMARK §71`）。
  `transparent_copy.comp.glsl` 把 `commands[order[j]]` 复制到 scratch 命令
  缓冲，透明组从逐几何 MDI 改为 1 次 MDI；`drawCalls` 统计改为真实口径。
  hitos 真实 MDI 204→84、draw 0.231→0.075 ms；ferrari 11→7、0.094→0.063 ms；
  ferrari 帧哈希逐位不变，门禁 14/14。

- 第 58 轮：子 tile 激活（尝试后回退，2026-12-10，`BENCHMARK §72`）。
  按 tile 前缀长度门控实例；1M 上 active 428,608 → 418,880（−2.3%），fps
  持平，cull 派发开销抵消收益。另发现 MX550 驱动对 cull 快速路径的等价重构
  敏感（300752 → 299800），故整项回退；门禁 14/14、帧哈希恢复。

- 第 59 轮：gather 记录压缩 48→40 B（无损，2026-12-10，`BENCHMARK §73`）。
  去掉绘制路径从不读取的 propertyId/tileId，`GatherRecord` 用标量成员保持
  std430 stride=40（含 vec4 会被抬回 48）；1M gl-buffer 111.3→103.6 MB。
  不做到 32 B：只能有损压缩四元数，会改变帧哈希基线。门禁 14/14、哈希不变。

- 第 60 轮：预算单位统一（2026-12-10，`BENCHMARK §74`）。`setBudget()` 在
  唯一交汇点把控制器的实例等效预算换算成成本（`instances * totalCost /
  instanceCount`），与 sustained cost cap 同单位。1M：active 424,000 →
  442,432（+4.3%），fps/p95 持平。门禁 14/14、帧哈希不变。

- 第 61 轮：大 tile 数下的并行 tile 排序（2026-12-10，`BENCHMARK §75`）。
  T ≥ 8192 时重排改用 Taskflow 并行 pdqsort（比较器全序，结果与串行一致）。
  77,500 tiles motion：`sched` 3.72 → 2.42 ms（−35%）。门禁 14/14、哈希不变。

- 第 62 轮：几何名称序列化（2026-12-10）。`writeModel` 把
  `GeometryBuild.name` 追加到 property strings 池并填
  `GeometryEntry.nameOffset/nameLength`；旧文件 0/0 仍读为空
  （`GeometryView.name` 向后兼容）。`tools/fvm_sanity.py` 解析并打印
  non-empty 计数/示例。验证：occlusion_walls 重转 =>
  `geometry names: 1/1 non-empty e.g. ['Cube']`；旧 stress_310k 仍
  0/1；新资产 `--validate` 双 PASS；gates 8/8、frame-hash 不变。

- 第 63 轮：正确性批量 + S1 同口径 A/B + 64 代理负结果（2026-12-10）。
  `validateVisibleCounts` 扩展到边/救援/代理/透明命令段；由此发现
  `commandCount()` 少算一（返回 `3G+2`，实际分配 `3G+1`），越界读取触发
  `GL_INVALID_OPERATION` 导致校验读回全零，已修为 `3G+1`。HUD Hierarchy
  缓存改为 path+count 键；CLI 未知参数/缺值打印警告；`--orbit-pitch` 钳制
  到 ±89°。S1_Combined 同口径：默认 cap 59.5 fps（108,361/140,105），
  `--all-tiles` 47.5 fps（140,105、59.9M tris）；Hi-Z 在该视角剔除 0 tile，
  说明 S1 是顶点吞吐受限，默认靠 cap 保 60。4x4x4=64 代理盒实验：drawn
  三角形与 fps 完全不变（大构件 AABB 跨多个 cell），已回退并记录负结果。
  bindless 纹理（Hi-Z/SSAO/depth）删除前补做 non-resident（缓冲此前已做）。
  门禁 8/8、frame-hash `0xbd2e4a53a1eed5a6` 不变。

- 第 64 轮：转换器流形优先连通分量拆分（2026-12-10）。新增
  `--manifold-split`（默认关，关闭时输出逐字节不变）、
  `--manifold-min-tris`（默认 512，小碎片并入 `_rest`）、
  `--manifold-max-pieces`（默认 64，0=不限）。`splitByComponents` 按共享
  位置并查集求连通分量，先于 `--split-tris` 八叉树执行；分量重建
  `finalizeMesh` 时跳过闭合体积定向，避免空心体内壳被翻转。实例构建本就
  按 piece 展开，故一个网格拆成 N 个同变换实例。实测：S1 25,248→25,625
  geometries、140,105→155,009 instances，drawn/fps 不变（IFC 已按构件
  分网格）；GNI 城市 drawn 482,089→455,292（−5.6%）、fps 2,408→2,454；
  合成城市块 drawn −11.2% 但 0.4 ms 帧由开销主导，fps −9.6%。分量共用
  实例变换，tile AABB 并集不变，收益只在逐实例视锥剔除；要让 tile AABB
  变紧需把分量质心烘焙进实例平移（未做）。三资产 validate PASS；
  `--manifold-split --split-tris 1000` 组合路径 PASS（BENCHMARK §77）。

- 第 65 轮：透明逐实例远到近排序（2026-12-10）。新增
  `transparent_sort.comp.glsl`：每个透明几何一个 workgroup，把可见实例的
  gather 记录按相机距离做 bitonic 降序（512 条/几何上限，20 KB shared），
  写入独立 `transparentGatherSsbo`（偏移表 `transparentOffset[g]`，容量=透明
  几何容量之和）；`transparent_copy.comp.glsl` 把命令 `baseInstance` 改写为
  该块偏移，透明绘制绑定 `transparentGatherVao`。>512 的几何退化为 compact
  顺序；救援段不排序并恢复主 gather VAO。`validateVisibleCounts` 增加排序
  校验（距离非增 + geometryId 匹配）：S1 248 个透明几何、190 个多实例、
  max=194，双 PASS；深度哈希 `0x10d1194714192e30` 不变，S1 颜色哈希恰好
  不变（该视角透明实例重叠不足以改变混合结果），fps 47.2 vs 48.2（噪声）。
  VRAM +126 KB 数据 +101 KB 偏移表（S1）；门禁 8/8、frame-hash
  `0xbd2e4a53a1eed5a6` 不变（BENCHMARK §78）。

- 第 66 轮：距离雾 + 轴对齐剖切面（2026-12-10）。雾：
  `--fog <start> <end>` / `--fog-color` / `--no-fog`，fragment 按相机距离
  mix，深度哈希不变（stress 仍 `0xbd2e4a53a1eed5a6`，颜色
  `0xa16f75e1a294dc83` → `0xe4175583d32ed2da`）。剖切：
  `--clip-axis x|y|z` / `--clip-value` / `--clip-invert`，fragment discard
  正侧 + cull 按实例世界球整体剔除；stress x=0 可见 299,728 → 4,423，
  深度 `0xd23252c247217858`。HUD 增加 Fog 与 Section plane 控件。
  `--validate` 在剖切开启时跳过 hide-instance（受害者可能被剖掉，
  cull-outputs 仍 PASS）。两项默认关；门禁 8/8（BENCHMARK §79）。

- 第 67 轮：转换器 WIC 纹理提取（2026-12-11）。`converter_texture.{h,cpp}`
  用 Windows WIC（系统 API，无第三方编解码器）解码图像：内嵌
  `ufbx_texture.content`（内存流）与外链文件（按 FBX 目录解析相对路径）。
  `fbx2fvm` 关闭 `ignore_embedded`，对每个 ufbx 材质取
  `pbr.base_color.texture`（否则 `fbx.diffuse_color.texture`），转 RGBA8 写入
  既有纹理表/数据段（entry 0 = 无纹理，像素内容去重）；材质表键改为
  (face color, textureId)。新增 `tools/gen_textured_fbx.py` 生成贴图立方体
  测试资产（外链 PNG / 内嵌 base64 两种）。证据：两种模式均
  `decoded=1`、viewer `[tex] active=1`、颜色哈希 `0xffeaad7c4d30240e`
  （无纹理对照 `0x5ab37f564c09c17c`，外链与内嵌一致）。新门禁
  `textured-convert (WIC)`，门禁 9/9（BENCHMARK §80）。限制：仅 base-color/
  diffuse 贴图、UV set 0、转换侧仍存原始 RGBA8。

- 第 68 轮：VRAM 预算策略可恢复 + 顶点色丢弃警告（2026-12-11）。
  `applyVramBudget` 超预算分支原先直接改写全局 feature 配置（关 Hi-Z/SSAO、
  压 maxActive），会污染后续所有模型；现在 `ViewerApp` 记录策略前的值，
  在下一个放得进预算的模型加载时恢复（实测 8 MB 预算下 stress 超预算 →
  切换到小模型后打印 `under budget: restored HiZ=1 SSAO=0
  maxActive=4000000`）。转换器对有 `LayerElementColor` 的网格打印一次
  “vertex colors ... dropped” 警告（stderr，二进制输出不变，
  occlusion_walls SHA-256 仍 `A179E172...`）。门禁 9/9
  （BENCHMARK §81）。

- 第 69 轮：大资产驻留压测（2026-12-11，`BENCHMARK §82`）。用合成的
  `build/bench/stress_1m.fvm`（1M 实例、16 chunk、247 MB）在 4-slot 紧池下跑
  `--inst-residency-test`：PASS，驻留 chunk=[6,9,13,14]（按调度优先级而非
  id 顺序），池 12 MB。`--validate --all-tiles` 在 4 slots 下 cull-outputs
  PASS、hide-instance 不适用（受害者可能不驻留）；16 slots 全驻留时双 PASS。
  之前“需要几百 MB 资产”的阻塞项由自建资产解除。

- 第 70 轮：实例驻留排序并行化（2026-12-11，`BENCHMARK §83`）。新增共享
  `gpu/parallel_sort.h`，tile 排序与 `inst_sort` 都用 Taskflow 并行 pdqsort
  （全序比较器，结果与串行一致）。77.5k tiles：`inst_sort` 5.51→1.70 ms，
  两排序合计 7.93→4.79 ms（−39%）。门禁 15/15、哈希不变。

- 第 71 轮：合并后基准刷新 + 遥测遍历合并（2026-12-11，`BENCHMARK §84`）。
  合并上游后重跑 1M（73.0 fps，active 320,064，受上游 VRAM 策略恢复影响）
  与 77.5k-tile（sched 2.93 / inst_sort 1.72 ms），无回归；遮挡延后与
  IO-pending 遥测合为一趟 O(T) 遍历。门禁 15/15、哈希不变。

- 第 72 轮：几何 slab 重载去掉同步读回（2026-12-11，`BENCHMARK §85`）。
  `initGeometrySlab` 时一次性缓存主/pick 命令模板；每 chunk 换入从模板重建
  3 段命令写回，消除 9 次同步 `glGetBufferSubData`。ferrari_split 深度/颜色
  哈希与改前逐位一致；门禁 15/15。

- 第 73 轮：大/合成模型批量基准（2026-12-11，`BENCHMARK §86`）。
  7 个 big 模型 + 1M/77.5k-tile 压力资产离屏 3 s：真实模型 204–2,419 fps，
  压力资产 66–81 fps（默认 cap 下 active 24–27 万），无回归。

- 第 74 轮：交互期预算随帧目标自适应（2026-12-11，`BENCHMARK §87`）。
  `--motion-test` 旋转缩放时旧的 7/12 ms 固定死区把预算压到 1024，1M 只显示
  37 万实例；改为帧目标比例（8.3–14.2 ms clamp + 0.78/0.90 AIMD）后，
  同等 60 fps 下 active 41–42 万、drawn 4.84–4.91 M（+10%）。`--no-interactive-budget`
  可回退；门禁 15/15、哈希不变。

- 第 75 轮：较大真实模型（S1_architectural IFC，2026-12-11，`BENCHMARK §88`）。
  `ifc2fbx.py` 三角化 16,650/16,653 个产品（3,207 去重几何，62.7 s）→
  `fbx2fvm` 生成 19.2 MB FVM（3,154 几何 / 16,650 实例 / 33 tiles）。
  `--validate --all-tiles` 双 PASS，1.67M 实例化三角形，540 fps。
  本地“较大实际模型”缺口已补上（转换链可复现）。

- 第 76 轮：HUD 后处理开关（2026-12-11）。Statistics 面板新增
  Post-processing 分区：SSAO（含半径）、TAA、Alpha blend、Feature edges、
  Backface culling 复选框，全部经 feature bus 生效；MSAA 显示为只读状态
  （启动时由窗口像素格式决定）。门禁 15/15、窗口截图确认面板显示。

- 第 77 轮：assets 扁平化与小件清理（2026-12-11）。`external/big/*.fbx`
  与 `output/big/*.fvm` 上移到各自父目录（一个目录即可看到全部模型），
  `viewer_app.cpp` 的 big 子目录扫描随之删除。删除重复/临时小件：
  `build/bench` 中已复制到 output 的 1M/77.5k-tile/S1/hitos-50k FVM、
  可再生的 `bin/uigen_*.fvm`、`.scratch/` 全部内容、过期的
  `build/ifc_*` 产物。`assets/output/fixtures/` 与五个官方模型保留。

- 第 78 轮：HUD 紧凑化（2026-12-11）。Statistics 面板用
  `SetWindowFontScale(0.8f)` 缩小字号，并把成对信息合并到一行
  （FPS/帧时、CPU/提交、顶点/三角/实例/tile、draw/cull、颜色/背面、
  后处理复选框并排、调度/成本/预算/目标、显存/RSS）。截图确认布局，
  门禁 15/15。

- 第 79 轮：窗口 resize + TAA 稳态 + HUD 字号（2026-12-11，`e49f9ca`）。
  `width/height` 改为可变成员，处理 OSG RESIZE 事件（视口、相机 aspect、
  pick 投影、渲染目标全部跟随；900x600 窗口截图验证）。TAA 的 Halton 抖动
  只在相机移动时推进，静止画面收敛而不再每帧换子像素（边缘闪动），并在
  模型加载时重置 TAA 历史。HUD 字号恢复 100%，逐 zone 耗时改为一行自动
  换行。门禁 15/15。

- 第 80 轮：调度优先级死锁修复（2026-12-11，`BENCHMARK §89`）。cap 冻结在
  activeCost 时，回收段的严格 `>` 使新进入视野的 tile 既不激活也不驱逐；
  现在 cap 阻塞屏内 tile 即触发按优先级驱逐屏外 tile。新增
  `--cap-rotate-test` 探针（暂未入门禁，8 s 短跑阈值待标定）；77.5k tiles
  旋转期实测每帧驱逐 1–3 个 tile。门禁 15/15、哈希不变。

- 第 81 轮：大资产 VRAM cap 验证 + auto-slab 计费/防 thrash（2026-12-12）。
  S1_Combined（315 MB 文件 / 199.2 MB GL buffers）与 GNI_Model6_Complex
  （221 MB / 128.2 MB）在 `--vram-budget-mb 512/1024/2048 --geom-residency-test`
  下全部 PASS（整块驻留，`chunks=0/0`；48.3 / 337 fps @ `--all-tiles`）。
  修正 auto-slab 计费：`geometrySlabSlotBytes()` 漏算 UV 槽位（2 float/vertex），
  S1@128MB 旧为 31 slots × 5.9 MB = 181.8 MB（预算 106.2 MB），现 18 slots。
  预算路径在“槽位装不下单 tile 的 1/4 chunk 集”（`geometryMaxChunksPerTile()`）
  或 `--validate` 参考模式时跳过 slab（后者一 chunk 一槽会把每块补齐到最大块，
  25k × 5.9 MB）；跳过时保留全量几何并报告超预算，避免整块驱逐进入
  `geomBudgetEvicted` 黑屏。证据：S1@128MB 6.7 fps/150 ms → 47.5 fps；
  `--validate --all-tiles`@128MB cull-outputs PASS 140,105、hide-instance
  PASS 140,104；显式 `--geom-slab-slots 2`（pipe_network_1m）residency PASS。
  门禁 10/10。测试集清理（2026-12-12）：`assets/output` 每系列只保留最大模型，
  删除 21 个 FVM（764 MB）；门禁引用的 stress_310k / occlusion_walls_proxy /
  pipe_network_359k 保留，pick 门禁的 S1_Electrical 回退项同步移除。
  保留集：stress_10m、S1_Combined、pipe_network_1m、GNI_Model6_Complex、
  stress_310k、Hospital_mech、Revit_Prefab_Concrete、pipe_network_359k、
  Holter_Tower、Viadotto_Acerno、occlusion_walls_proxy、Dordrecht_Underground、
  City_BGT、DigitalHub_SAN。

- 第 83 轮：屏幕中心次键 + benchmark 标准（2026-12-12，`BENCHMARK §97`）。
  调度排序改为“投影面积 log2 分桶（64 桶/octave）→ 屏幕中心因子（NDC 半径
  1-r）→ 精确面积 → 角尺寸 → tile id”，对应 CesiumJS foveated priority
  digits；`--no-center-priority` 回退。固定 cap A/B（S1，`--hard-max-active
  --max-active 90000`，3 次）：fps/active 相同（60.2–60.3，89,929），drawn
  37.45M → 37.55M（+0.27%，逐次确定）。未固定 cap 时策略 B 的均衡在
  52k–112k active 间抖动，不能用于排序 A/B。
  新增 `docs/BENCHMARK_STANDARD.md` + `tools/bench_standard.py`
  （window-static/motion、offscreen-throughput、validate、SHA/GPU/flags 记录、
  3 次中位数、JSON 基线比较，失败退出码 1）与 `bench/baseline_rtx2060s.json`
  （3×10s：stress 60.1、pipe_1m 60.1、S1 60.1/60.0）。门禁 11/11。
  后续：`center=` 中心覆盖率遥测（`--center-coverage`，默认 0.5）加入；
  S1 固定 cap 30k/50k/90k 三档 A/B 显示中心次键为中性（覆盖率差 ≤0.0002、
  fps 相同），加权变体（w=1/2）反而降低覆盖率故删除；覆盖率的
  drawn-triangle 检查只在 `--pinned-active` 下启用（策略 B 均衡 56k–112k 抖动）。
  又：Cesium 式 foveated deferral（`--foveated-defer`，`--foveated-cone`，
  默认关）已实现；A/B 无中心覆盖率收益（cone 0.6 反而更低），故保持默认关。

- 第 84 轮：透明排序上限 512→4096 + zlib 纹理 alpha 分类修复（2026-12-12，
  `BENCHMARK §98`）。发现 `classifyTransparency` 跳过 `format==1`
  （zlib RGBA8，§92 起为转换器默认），半透明纹理被误判为不透明；改为先 inflate
  再扫描 alpha。`transparent_sort.comp.glsl` 改为在共享内存排序
  `(key, 源索引)` 8 字节对（32 KB），上限 4096，bitonic 网络按实际 count 取整，
  小集合不付全代价；`validateVisibleCounts` 同步校验到 4096。
  证据：`gen_textured_fbx.py --alpha 0.5` 生成半透明贴图立方体，
  `fbx2fvm --instances 600` => `[transparent-sort] geometries=1 multi=1
  maxCount=600`，cull-outputs/hide-instance 双 PASS，600 条记录远到近校验 PASS
  （此前 >512 直接跳过）。门禁 11/11、frame-hash 不变。

- 第 85 轮：转换器侧 BC1 编码（2026-12-12，`BENCHMARK §99`）。
  `converter_texture` 新增确定性 BC1/DXT1 编码器；`fbx2fvm --texture-bc1`
  写 `TextureRecord.format=2`（viewer 已有的压缩纹理池）。64x64 checker：
  纹理 16,384（raw）/223（zlib）→ **2,048 B**（BC1），FVM 18,701/2,540 → 4,365 B；
  `[tex]` 显示使用压缩池 `[0/0,1/1]`，颜色哈希与 raw/zlib 完全相同
  `0xf739266a87724b7b`（块内纯色，BC1 无损）。zlib 对该合成图更小，但 BC1 是
  固定码率（1/8），对照片类纹理才是收益点。`textured-convert` 门禁加入 bc1
  构建并要求同哈希；门禁 11/11。

- 第 86 轮：转换器支持纹理 UV set（2026-12-12，`BENCHMARK §100`）。
  `extractMesh` 原固定读 UV0；现在按首个带纹理材质的 `ufbx_texture.uv_set`
  在 `mesh.uv_sets` 中匹配，非 0 时打印 `[fbx2fvm] uv set: ...`。
  `gen_textured_fbx.py --uv-set <n>` 把 `UVSet` 写进 Texture 的
  `Properties70`（直接 `UVSet:` 键 ufbx 不读），UV1=UV0 的镜像坐标。
  证据：64x64 checker `--uv-set 0` 颜色哈希 `0xf739266a87724b7b`，
  `--uv-set 1` => `uv set: mesh 'TexturedCube' uses UV set 1`、颜色哈希
  `0x71552b7fb301aee7`（确实换了采样坐标）。默认路径不变，门禁 11/11。

- 第 87 轮：场景图节点携带源端原生 id（2026-12-12，`BENCHMARK §101`）。
  `SceneNodeRecord` 增 `uint64 sourceId`（16→24B），值为该节点对应的
  ufbx element id；转换器在 `ufbx_free_scene` **之前**按实例的
  unit-separator 链建立索引（首版在 free 之后访问已释放 scene，直接崩溃，
  已修），并打印 `[fbx2fvm] scene nodes: N (source ids M)`。
  证据：立方体 `nodes: 2 (source ids 2)`，viewer
  `selected-node=1 name='TexturedCube' ... sourceId=2`（对应 FBX `Model: 2`），
  `[select-node-test] PASS`；pipe_network 358,801 节点全部带 id。门禁 11/11。

- 第 88 轮：透明排序超过 4096 条时的近似有序回退（2026-12-12，`BENCHMARK §102`）。
  256 桶距离直方图选阈值 → 最近 4096 条进共享内存精确 bitonic 排序，
  其余按 compact 顺序写在前部：块布局 `[远端未排序][最近 4096 已排序]`。
  `validateVisibleCounts` 校验该布局（尾部非增 + 远端不近于近端）。
  证据：5,000 实例夹具 `maxCount=5000`，validate 双 PASS；故意反转比较时在
  instance 904 报错（证明检查真实执行且近端从 count-4096 开始）；600 实例
  夹具与 S1_Combined 仍 PASS；门禁 11/11。

- 第 89 轮：转换器侧 BC7 mode 6 编码 + 压缩纹理 alpha 分类修复（2026-12-12，
  `BENCHMARK §104`）。`encodeBc7`（单 subset、7-bit 端点 + 每端点 1 个 P-bit、
  4-bit 索引、锚点 3-bit），`--texture-bc7` 写 format=3；BC7 池由 viewer 已有
  路径上传。发现并修复：BC7 材质原先一律判为透明（alpha 无法便宜扫描），
  导致不透明模型整体走透明趟、深度不写。`TextureRecord.flags` bit0 记录源
  RGBA8 是否含 alpha（转换器写入），BC1/BC7 分类据此判断。证据：64x64 checker
  raw/zlib/BC1/BC7 深度哈希一致 `0xd326f88b8cb20336`；BC7 颜色哈希
  `0xd2054f439299b68e`（mode 6 单 P-bit 对 0/255 混色固有有损，不同于 BC1 的
  独立 5/6/5 端点）。新增门禁 `textured-convert (BC7 mode 6)`（要求压缩池、
  深度哈希一致、颜色哈希等于记录值）；门禁 12/12。

- 第 90 轮：out-of-core 评估 + HUD 源端 id（2026-12-12）。评估结论：
  已落地 mmap、实例 chunk 池 + 页表 LRU、几何 slab（含 UV）LRU、纹理逐层 LRU；
  仍全量常驻的是 gather（40B/实例）、slot 映射（4B）、选择掩码（4B）与命令环
  （stress_10m：gl-buffer 1030.8 MB，固定部分 585.5 MB，其中 gather 家族约
  440 MB）。**未按 active-set 上限裁剪 gather**：compact slot 空间是静态
  per-geometry 前缀和布局，裁剪需在 cull/gather/透明排序/validate 全部加钳制，
  且软 `maxActive` 不是硬上界（屏内 tile 受保护可超限），错误的界会静默破坏
  相邻几何；唯一可证明安全的 `min(n_g, maxActive)` 只对单几何超限的合成模型
  有效。决定保持全量，记录在 `TODO_REMAINING` 的 Out-of-core assessment。
  另：HUD SceneGraph 节点显示 `src=<sourceId>`；修正调度器排序注释与实际
  比较器不一致（去掉未实现的 nearest 项）。门禁 12/12。

- 第 91 轮：场景图面板消费持久化层级 + 救援段结论（2026-12-12，`BENCHMARK §105`）。
  `buildSceneGraph` 优先使用 FVM 的 scene-node 段（parent/name/sourceId/实例映射），
  `node_path` 派生树仅作旧文件回退；HUD 树、子树 S/H/Iso 与 CLI 节点测试共用该图。
  证据：立方体 `selected-node=1 ... path='TexturedCube' subtree-instances=1
  sourceId=2`、`[select-node-test] PASS`；pipe_network nodes=358,801。
  `--hiz-rescue` 复测：77.5k-tile 资产 `candidates=2759 rescuedInstances=0`、
  occlusion_proxy `candidates=0 rescuedInstances=0` ⇒ 透明救援段无可排序内容，
  该项按实测关闭（若未来救援生效需把救援区间纳入透明块）。门禁 12/12。

- 第 92 轮：场景图节点携带源端类型与局部变换（2026-12-12，`BENCHMARK §106`）。
  `SceneNodeRecord` 24→64B：`sourceType`（ufbx element type）、`translation[3]`、
  `scale[3]`、`rotation[4]`（四元数）。转换器在释放 scene 前从 `ufbx_node`
  复制；HUD 显示类型名，CLI 测试打印类型与平移。
  证据：立方体 `type=mesh translation=(0 0 0)`、`[select-node-test] PASS`；
  pipe_network 358,801 节点，`Part_0120821 ... sourceId=120827 type=mesh
  translation=(84.000 24.000 -8.000)`。旧文件字段为零/单位值（可选段）。
  门禁 12/12。

- 第 93 轮：几何 slab chunk 顶点跨度修复 + 单几何驻留结论（2026-12-12，
  `BENCHMARK §107`）。`configureGeometrySlab` 用 `positionCount`（分量数，
  vertexCount*3）当作顶点数，导致每个 chunk 大 3 倍：slab 多占 3 倍显存，
  且单几何大模型（terrain 2.09M 三角、5.99M 顶点）开 slab 直接崩溃。已除 3。
  证据：terrain_whole + slab 由崩溃 → 558.5 fps、`slabMB=115.42`、residency
  PASS；`--validate --all-tiles` 双 PASS；terrain_split（45 几何）2 slots 下
  residentChunks=2/45、PASS、2086.9 fps；S1@128MB 的 slot 数 18→42（仍因
  per-tile 644 跳过）。单几何内部 submesh 驻留**按设计不做**：一个几何只有
  一条间接命令，分片只能部分绘制；转换期 `--split-tris`/`--manifold-split`
  才是支持路径（同一 terrain 全量 1 chunk vs 拆分后 45 chunks）。门禁 12/12。

- 第 94 轮：slab 修复后的基准复核 + 约束项关闭（2026-12-12）。
  `bench_standard.py --baseline bench/baseline_rtx2060s.json`（3 模型 ×
  static/motion × 3 次 × 10 s）=> **PASS**：全部 59.9–60.2 fps，p95 ≤18.41；
  S1 的 drawn 因策略 B 均衡在运行间摆动（本次 −33%，均 60fps），故覆盖率检查
  只在 `--pinned-active` 下启用。记录写入 `bench/post_fix.json` 和
  `BENCHMARK §95.1`。`TODO_REMAINING` 把 ASTC（硬件不暴露）、Present 尾部
  （平台同步）、单几何 submesh（按设计）标为 closed by constraint。

- 第 95 轮：调度策略调研 + 实例加载排序缓存（2026-12-12，`BENCHMARK §108`，
  `SCHEDULING §11`）。调研整理了 CesiumJS 3D Tiles（基础/skip/most-detailed
  遍历、foveated SSE、移动期请求裁剪、loadSiblings、祖先回退、progressive
  resolution）、SVT feedback、Hoppe 渐进网格等策略，并逐条映射到本仓库、
  标注证据与风险（SCHEDULING §11）。首个落地项：`inst_sort` 在四个输入
  （激活集/Hi-Z mask/调度优先级/眼位）逐字节不变时复用上次顺序。
  实测（stress_tinytiles，离屏 3 s，profile）：`inst_sort` 1.2676 → **0.1331
  ms/帧**（−89%），fps 111.6 → 118.4。其余为渲染噪声。门禁 12/12、哈希不变。

- 第 96 轮：选择感知调度（2026-12-12，`BENCHMARK §109`）。选中 tile 在优先级
  遍历前先激活（共享 `tryActivate`，不重复 cap 逻辑），并在两处驱逐循环中被
  保护；`--select-priority/--no-select-priority`，遥测 `sel=active/total`。
  `--select-node-id`/`--select-name` 现在在循环前生效（`applyPendingSelection`）。
  证据（S1，固定 cap 40000，IfcWall=8,836 实例/136 tiles）：预通道关闭 39/136，
  开启 40/136；加驱逐保护后两者均 40/136。离屏 fps 在同配置下 80–295 波动，
  不做 fps 结论。门禁 12/12。

- 第 98 轮：实例加载顺序改为 O(T) 走调度顺序；后台排序负结果（2026-12-12，
  `BENCHMARK §111`）。先实现 Taskflow 后台排序 + 次帧消费，实测运动帧无收益
  （活跃集每帧变化，结果不匹配、仍走同步回退），已回退。改为直接按
  `scheduler->tileOrder()` 两趟（Hi-Z 可见优先）构建加载顺序，O(T)、无排序。
  证据（stress_tinytiles 运动，profile）：同步排序 0.5272 → **0.1451 ms/帧**
  （−73%）；静态帧保持 0.1331（缓存）。门禁 12/12、哈希不变。

- 第 99 轮：后台排序保留为实验开关（2026-12-12，`BENCHMARK §111`）。
  按审阅要求把双缓冲后台排序以 `--async-inst-sort`（默认关）重新加入，
  O(T) 走顺序仍是默认。终树重测（stress_tinytiles 运动，profile）：
  默认 0.1453 / 0.1478 ms，`--async-inst-sort` **1.2181 ms**（活跃集每帧变化，
  后台结果不匹配、同步回退照常执行）。开关保留以便复现实验，文档记录负结果。

- 第 100 轮：法线贴图（2026-12-12，`BENCHMARK §112`）。`MaterialRecord.reserved`
  → `normalTextureId`（同一纹理表/池）；转换器解析
  `ufbx_material.pbr.normal_map.texture`；片元着色器用材质 UV 变换采样，
  以导数余切基（FVM 无切线）把切线空间法线转到世界空间；纹理 LRU touch 同时
  跟踪法线贴图。证据：64x64 立方体，带法线贴图 textureEntries=2→3、深度哈希
  不变、颜色哈希 `0xf739266a87724b7b` → `0xce9b727b6d09f37a`。新增门禁
  `textured-normal-map`；门禁 **13/13**。

- 第 101 轮：粗糙度/金属度贴图（尝试后回退，2026-12-12，`BENCHMARK §112`）。
  实现了 `MaterialRecord.mrTextureId`（56B 记录）、转换器解析
  `pbr.metalness/roughness.texture`、片元采样（glTF G/B 打包）与 LRU touch，
  但无法构造可验证来源：本版 ufbx 只在特定 PBR 材质模型上映射这两张贴图，
  现有资产与生成器都是 Phong；连接 `Roughness/Metalness/metalness/main|roughness`
  均解码出 0 张额外纹理。已全部回退，保持已验证的法线贴图状态（门禁 13/13）。

- 第 102 轮：透明排序全量有序（2026-12-12，`BENCHMARK §102`）。
  >4096 的块不再近似：先做全量全局 bitonic（太慢，O(log²n) 个 barrier），
  改为 **chunk 共享排序 + Merge Path 归并**（O(n log n)，每轮一个 barrier，
  双缓冲 scratch=2×pow2/几何，chunk 排序写到另一缓冲避免原地置换）。
  validate 现在校验整块远到近（去掉 4096 上限）。证据：600/5000/20000 实例
  夹具全部 cull-outputs/hide-instance PASS。代价注意：这些夹具是同一立方体
  叠加，透明绘制受 overdraw 主导（20k 运动 1.5 fps，开/关排序 668 vs 669 ms），
  排序自身成本无法端到端分离；算法收益以复杂度论证，不宣称帧时。门禁 13/13。

- 第 103 轮：最小 weighted blended OIT（2026-12-12，`BENCHMARK §114`）。
  新增 `--oit`（默认关）：RGBA16F 累积 + R16F revealage 目标（仅在开启时创建，
  共享场景深度），逐附件混合（ONE/ONE；ZERO/ONE_MINUS_SRC_COLOR），
  `uOit` uniform 复用同一着色器（附件 1 写 reveal），合成 pass 做
  `accum/max(a,eps)` 并乘以 `1-reveal`。实测：transp600 颜色哈希由
  `0x1a0f5b41b3f4c3b0` 变为 `0xe67b81c5dcbd4dc4`（近似，顺序无关）；
  transp20000 运动帧时 671 → 806 ms，**更慢**（overdraw 才是成本）。
  因此仅作为可选正确性路径保留，不作为优化；真正的 overdraw 降低需要
  分辨率缩放/剔除/alpha-to-coverage，未做。门禁 13/13。

- 第 104 轮：`--render-scale`（2026-12-12，`BENCHMARK §115`）。离屏路径按比例
  缩小场景目标与 viewport，最终 blit 放大到窗口（缩放时 GL_LINEAR）；拾取与
  HUD 保持原生分辨率，Hi-Z 深度捕获、SSAO、TAA、OIT 目标跟随缩放尺寸。
  证据（transp20000 运动 2s）：scale 1.0/0.5/0.25 => 659.8/51.8/20.9 ms
  （1.5→19.3→47.8 fps，约 32x）；S1 `--render-scale 0.5 --validate --all-tiles`
  双 PASS。默认路径逐位不变，门禁 13/13。

- 第 105 轮：自适应渲染比例（2026-12-12，`BENCHMARK §116`）。
  `--render-scale auto`（`--adaptive-render-scale`）：用最近 16 帧的 **p90**
  帧时在 [0.25,1.0] 间调整；下调按超出比例（`target/measured` 钳 0.5–0.95，
  冷却 200ms），上调 +5%（冷却 5s，需 p90 < 0.8×target）。选 p90 是实测结论：
  均值被尖峰主导而震荡、中位数忽略尖峰、p90 兼顾。证据（离屏运动 6s）：
  窗口 S1 60.2 fps 且 **0 次调整**；offscreen S1 3 次（对 20ms 尾部反应）；
  1M 0 次；transp20000 两次收敛到 0.25（稳态 p50 0.48ms，原 353ms）。
  默认仍为 1.0（opt-in），门禁 13/13、哈希不变。

- 第 106 轮：自适应缩放的自动化门禁（2026-12-12，`BENCHMARK §117`）。
  `run_gates.py` 新增两项：快速模型（occlusion_walls_proxy）必须 0 次缩放；
  overdraw 夹具（半透明立方体 ×20,000）必须至少 1 次且最终 ≤0.5。
  构建门禁时发现真实缺陷：决策需要满 16 帧窗口，1.5 fps 场景要等约 10 秒才
  首次降档（3 秒门禁 0 次）；热身改为 4 帧，p90 按已有样本计算。
  结果：`PASS (0 changes)` / `PASS (2 changes, final 0.25)`，门禁 **15/15**。

- 第 107 轮：gather/slot 缓冲按 active-set 上限逐几何裁剪（2026-12-12，
  `BENCHMARK §119`）。`capacity[g]=min(n_g,maxActive)`，`geomOffset` 增加
  `[G]` 哨兵；cull 越界槽只计数不写不画，gather/透明排序把可见数钳到同一
  容量，validate 期望 `min(count,capacity)`（无 cap 时仍报真溢出），cap 下
  跳过 hide-instance（受害者可能被丢弃）。证据（stress_10m）：槽位
  10,000,000 → 4,000,000，gl-buffer **1030.8 → 756.1 MB（−26.6%）**；
  cap 下 `--validate` cull-outputs PASS 4,000,000，`--all-tiles` 参考双 PASS
  （9,080,980/9,080,979）；251 fps。S1/1M/310k 均小于 cap，不受影响。
  门禁 15/15。

- 第 108 轮：精简无收益的调度开关（2026-12-12，`BENCHMARK §120`）。
  删除 foveated deferral（`--foveated-defer/--foveated-cone`，实测中心覆盖率
  0.2126 vs 0.2128）与后台实例排序（`--async-inst-sort`，实测 1.2181 vs
  0.1453 ms），连同其成员、CLI、遥测字段（`foveated=`）与用法文本。
  `center=/cov=/sel=` 遥测保留。默认路径不变：门禁 15/15、frame-hash
  `0x38b05ac9dc80f813`。

- 第 109 轮：移动期请求裁剪（实现并实测，默认关；2026-12-13，`BENCHMARK §121`）。
  Cesium 式：导航时若 `mult * eyeStep / tileDiameter >= 1` 则跳过激活（不丢弃，
  静止回填）。`--cull-moving/--no-cull-moving`、`--cull-moving-mult`，
  遥测 `movingCulled=`。实测（77.5k tiles 运动 4s）：mult=1 → 0；20 → 18–24；
  100 → ~140，fps 均 ~102–103 无变化；1M 管网（8 slot 池）mult=20 也无收益
  （172.8 vs 187.5，噪声）。结论：成本上限已限制工作集、遍历本就在离屏 tile
  停止，快转只触及少量 tile；高倍数只跳过可见 tile。保留为默认关的可选路径。
  门禁 15/15。

- 第 110 轮：剔除后绘制实例数作为覆盖度反馈（2026-12-13，`BENCHMARK §122`）。
  cull 在槽位钳制之后 `atomicAdd(tileDrawn[tileId], 1)`，reset 清零，回读环的
  staging 槽同时存放可见字与绘制数（2×T×4 B）。调度器在
  `--coverage-source drawn`（默认）下按 `0.25+0.75*min(drawn/tileInstances,1)`
  加权；未激活 tile 无数据、统一取下限，激活候选间的相对顺序不变。
  实测（occlusion_walls_proxy 离屏运动 6s，cov 指标仍用原始面积×代理覆盖度，
  非自指）：proxy 0.7500 → **drawn 0.9000（+20% 相对）**，fps 323/325（噪声）。
  drawn 源下 validate 双 PASS（proxy 120,000/119,999；S1 140,105/140,104）。
  门禁 15/15。

- 第 111 轮：内容 AABB 优先级评估（2026-12-13，`BENCHMARK §123`）。
  核查发现 TileRecord 的 AABB 已经是成员几何 AABB 变换后角点的并集
  （第 28 轮 `expandInstanceAabb`），不存在“半对角扩展”可去除；再存一个
  “紧”AABB 只会得到相同数值。剩余高估是盒内空区，已由 8 代理盒覆盖
  （4x4x4 变体实测无收益）。因此不实现，仅修正 `converter_tile.cpp` 中
  描述旧“半对角扩展”的过时注释。无代码行为变化，门禁保持不变。

- 第 112 轮：百万 tile 资产验证层级树假设（2026-12-13，`BENCHMARK §124`）。
  `fbx2fvm stress_10m.fbx --tile-size 8` => 10M 实例 / **1,250,000 tiles**
  （3.5 GB，`build/verify/stress_10m_t8.fvm`）。离屏运动 profile：
  **sched 7.782 ms/帧**（77.5k tiles 时约 0.105）、inst_sort 2.941、
  render 10.326、帧 44.2 ms。调度占 16.7 ms 预算近一半 ⇒ 层级/增量激活
  从“猜测”变为“有测量依据”；下一步低风险版是只对视锥内 tile 重排。
  无代码行为变化。

- 第 113 轮：视锥内 tile 重排（2026-12-13，`BENCHMARK §125`）。重排只排序
  可见 tile（priority>0），离屏部分按 id 序追加（导航期遍历本就在首个离屏
  tile 停止，空闲回填不依赖顺序）；全部可见（fit 视角）时原地排序即旧路径。
  `FVM_FULL_TILE_SORT=1` 可强制旧全量排序做 A/B。实测（1.25M tiles 离屏运动）：
  interior（`--orbit-distance-scale 0.2`）`sched` 5.859 → **3.915 ms（−33%）**，
  fps 34.5→36.8；fit 视角走同一路径，差异在噪声内。门禁 15/15。

- 第 114 轮：速度预测预取（实测中性，已回退；2026-12-13，`BENCHMARK §126`）。
  按运动方向对齐给前 256 个候选打分选前 8 个预取，并新增 `prefetchHits`
  （预取后仍驻留即激活的 tile 数）。实测 6s 运动：S1 48 vs 48，
  stress_310k 117–120 vs 117–120（噪声内）。排序已回退，命中计数与
  `prefetchHits=` 遥测保留。门禁 15/15。

- 第 115 轮：并行优先级计算（无收益，已回退；2026-12-13，`BENCHMARK §127`）。
  按 worker 分块并行计算每 tile 优先级，1.25M tiles interior 实测
  sched 3.915（串行前）/ 3.998、3.769（并行）/ 4.484（回退后），全在噪声内：
  该 pass 受内存带宽限制（每次重排写三个 1.25M 数组）。已回退。
  结论：百万 tile 的成本需要结构化方案（层级遍历少访问 tile），而不是并行。

- 第 116 轮：层级激活（cell-first 走法，opt-in；2026-12-13，`BENCHMARK §128`）。
  64 个连续 tile 为一 cell（Morton 序故空间连贯），先投影 cell 盒并按优先级
  排序，只对访问到的 cell 计算成员 tile 优先级；累计实例数覆盖预算 + cost cap
  余量后停止，未访问部分保留旧顺序（预算未尽时遍历继续，尾部最多陈旧一次重排）。
  实测（1.25M tiles interior 运动）：sched 4.925/4.500/4.074 →
  **3.458/3.209/3.626 ms（−20~30%）**，inst_sort 2.94→1.62，fps 31.6→33.3。
  开启时 `--validate --all-tiles` S1/proxy 双 PASS；stress_10m（cap）cull PASS。
  `--hier-activation` 默认关（只在合成百万 tile 资产上验证过收益）。门禁 15/15。

- 第 117 轮：层级激活全模型 A/B + 兄弟预取（2026-12-13，`BENCHMARK §129`）。
  `--hier-activation` 在 S1/1M 上 fps 更高但 active 下降 44%/64%（走法停止条件
  过早 + 未访问尾部保留陈旧 priority，激活遍历提前 break），因此**保持默认关**，
  待修复欠填充后再定。stress_310k 不受影响（全部装得下）。
  兄弟预取（tileId+1）实测降低 `prefetchHits`（S1 48→44；310k 122→110–113），
  已回退。门禁 15/15。

- 第 118 轮：层级激活的质量复核（2026-12-13，`BENCHMARK §129`）。加了“尾部陈旧
  priority 不 break”的保护后仍欠填充。`[sched]` 表明两者都填满同一 cost cap：
  base center=0.998、residentTiles=136、evicted=322；hier center=**0.651**、
  resident=75、evicted=594。即 hier 用同样的成本画了更少、更不中心的 tile，
  fps 提升是质量回退。`--hier-activation` 保持 opt-in 且不建议默认；
  百万 tile 的 sched 收益要成立需先让 cell 走法保质量（按成员优先级和排序、
  不激活陈旧尾部）。

- 第 119 轮：层级激活的保质量尝试（2026-12-13，`BENCHMARK §129`）。四项修正：
  不激活陈旧尾部、按上次观测的成员最大优先级排序 cell、对访问集做一次真实
  优先级排序、按整个工作集 cap 而不是每帧预算决定走法窗口。S1 中心覆盖率：
  基线 0.998；原始 0.651；+1-2 0.580；+3 0.837；+4 0.828。差距仍在：同样的
  cost cap 被更少、更贵的 tile 占满，AABB 大不等于屏幕中心覆盖。要顺序等价需
  heap 式跨 cell 归并（更大改写）。`--hier-activation` 保持默认关，百万 tile
  的 CPU 收益记录但不采用。门禁 15/15。

- 第 120 轮：层级激活的 heap k-way 归并（2026-12-13，`BENCHMARK §130`）。
  按 cell 盒面积上界做 best-first：命中才细化 cell（成员排序+游标），每次弹出
  全局最优 tile 并把 cell 以次优成员重新入堆。结果：质量恢复（S1 center
  0.998 vs 基线 0.998、resident 136、1M/310k 也一致），但速度收益消失
  （1.25M tiles sched 4.654/5.296 vs 基线 4.104/4.684 ms）——堆操作 + 细化多数
  cell 比全量排序更贵。结论：该设计不划算，`--hier-activation` 保持默认关，
  属可删除候选而非继续调优。

- 第 121 轮：删除层级激活路径（2026-12-13，`BENCHMARK §131`）。§128–§130 测了
  三版：快但质量差（center 0.65–0.84 vs 0.998）；heap 归并版质量恢复
  （0.998）但 1.25M tiles 时更慢（sched 4.65/5.30 vs 4.10/4.68 ms）。均非可用
  改进，故整体删除（约 200 行：调度器成员、CLI、用法文本）。门禁 15/15、
  frame-hash 不变。

- 第 122 轮：C++ 桌面端调度调研 + OSG 式上传延迟统计（2026-12-13，
  `SCHEDULING §12`）。调研 OpenSceneGraph `DatabasePager`（请求合并/按帧过期、
  compile→merge 两段流水线、常驻上限与过期、merge 延迟统计）、Godot、
  Filament、VTK、OpenUSD。可吸收项里落地了一个：实例 chunk 的排队延迟
  （`queuedTick` + `latMin/latAvg/latMax`，随 `[inst-residency]` 输出）。
  实测 1M 管网（默认与 2 slots / budget 1）均为 0 帧排队延迟 ⇒ IO 预算不是瓶颈。
  其余项要么已等价实现，要么因不采用 LOD 而不适用。门禁 15/15。

- 第 123 轮：C++ 桌面端调度源码补齐 + 遮挡滞回（2026-12-13，
  `SCHEDULING §12`）。实际拉取并阅读了 Godot `renderer_scene_occlusion_cull.h`
  （CPU HZBuffer、AABB 八角投影、mip 选择、512 texel 采样上限、**可见后保留
  9 帧防闪烁**）与 Filament `filament/src/details/View.h`（可见性位掩码、
  partition 压紧、JobSystem 并行剔除、PID 动态分辨率）。吸收 Godot 的遮挡滞回：
  `--occlusion-hold`（默认 9）。实测：1M 管网 evicted 316→317、S1 325→324、
  fps 不变（中性）；occlusion_walls_proxy `occlusion-deferred` 1→0、fps
  296→314。门禁 15/15。
- 第 124 轮：VTK/OpenUSD 源码依据 + PID 动态分辨率尝试（2026-12-13，
  `SCHEDULING §12`、`BENCHMARK §132`）。实际阅读 VTK `vtkLODProp3D.h`
  （实测渲染时间 + AllocatedRenderTime 选级、独立拾取 LOD）与 OpenUSD
  `HdRenderIndex.h`（脏列表两阶段同步、TBB 并行收集、通知批处理、prim id 压缩）。
  按 Filament 思路实现 PID 控制律（`FVM_SCALE_PID=1`）替换阈值律：S1 变更 3→11 次、
  1M 4→18–19 次，fps/p99 无改善（1M 略差）。PID 保留在环境开关后，阈值律仍是
  默认，文档记录不采用。门禁 15/15。

- 第 125 轮：水密模型自动背面剔除（2026-12-13，`BENCHMARK §134`）。
  `RawMesh::closed`（finalizeMesh 的流形检查结果）持久化为
  `kFlagAllClosed`（全几何水密时），viewer 对这类模型自动开启背面剔除
  （显式 --backface/--no-backface 优先），打印 `all-closed`。证据：
  立方体与 pipe_network(359k) 均 `on (all-closed)`，后者 228.7 vs 221.7 fps
  （+3.2%）；S1 混合模型不变（手动 `--backface` +3%）。BC7 门禁颜色常数随之
  刷新（深度不变）。门禁 15/15。

- 第 126 轮：不透明绘制顺序（前到后）实验（2026-12-13，`BENCHMARK §135`）。
  按几何中心距离近到远重排不透明命令（复用拷贝着色器写 scratch 命令缓冲，
  单次 MDI；`FVM_NO_OPAQUE_ORDER` 可关）。实测 S1 整体视角 50.2/50.1 vs
  50.3/50.1 fps、室内 76.9 vs 78.4 fps，无收益且略亏（每次重排一次拷贝）。
  与 §133 一致：early-Z 只能省片元，S1 是顶点/三角形受限。已回退；当时代码
  `--validate --all-tiles` 双 PASS（140,105/140,104）。门禁 15/15。

- 第 127 轮：LOD 决策再次确认（2026-12-13）。在 §133/§135 的证据下
  （S1 整体视角受 GPU 三角形吞吐限制，非 LOD 优化均无收益），用户选择
  “维持现状”：60fps 保持，S1 整体视角显示 56–112k/140k 实例，室内可全量。
  “显示全部内容且 60fps”不再作为目标；不实现 LOD/mesh shader。无代码改动。

- 第 128 轮：交互期降载策略（2026-12-13，`BENCHMARK §136`）。用户明确：
  交互旋转期间允许少显示部分模型、允许分帧渲染，作为无限大场景的前提。
  落地：交互代理阈值默认 2 px → **32 px**（仅运动期生效，静止恢复全细节）。
  实测（离屏运动 5 s）：S1 8.25 ms/121 fps → **2.72 ms/368 fps**；
  1M 管网 9.17 ms/109 fps → **6.67 ms/150 fps**（+37%）。分辨率缩放对 S1
  无效（顶点受限，已测），但代理盒直接削减三角形，因此有效。门禁 15/15
  （静止路径不变）。

- 第 129 轮：交互降载测试矩阵与采纳配置（2026-12-13，`BENCHMARK §137`）。
  六个模型（S1/1M/310k/GNI/Hospital/Revit）× 三种配置（32px、50px、
  50px+自适应缩放）运动实测：50px 在每个模型上等于或优于 32px，故交互代理
  默认改为 **50 px**；`--render-scale auto` 在 S1（304.6→396.9）与 1M
  （144.5→173.4）再加 10–19%，其他模型中性，保持 opt-in。active 实例数不变
  （代理只改变运动期的表示精度，不减少可见实例）。静止画面不受影响；
  门禁 15/15。

- 第 130 轮：修复交互后的持续闪动（2026-12-13，`BENCHMARK §138`）。
  现象：S1 鼠标停止后 active 每秒在 52k↔140k 间摆动（2.5x），costCap 恒定。
  诊断（临时 FVM_SCHED_DEBUG）：cap 自身在 190k↔366k 振荡 - GPU 时间滞后于
  激活数帧，cap 增长→激活→GPU 冲到 21ms→cap 被砍→驱逐→GPU 8ms→再增长。
  `--no-cost-cap` 完全稳定，确认来源；`--no-hiz` 仍摆动。
  修复：①收缩需连续 3 个超目标样本；②收缩按比例（最多砍 25%）；③收缩后
  60 帧禁止增长，增长限 2-5%/步；④屏内驱逐每次最多 16 个 tile（原 8192）；
  ⑤空闲回填不再触发回收。
  结果：S1 空闲 10-20s 内 active 恒为 ~22k（摆动 1.0x）、61 fps。
  后续发现并修复：①cap 在长时间运行中会被持续按比例削减直到 active=0
  （测得的 GPU 时间含 present 等待，不随内容下降）→ 加 10% totalCost 下限；
  ②视线中心不显示 → 中心因子改为乘性权重（边缘 0.5×、中心 1.0×），不再只是
  tie-break。修复后 S1 窗口 30s：active 恒为 77,641（min=max），61 fps；
  8s 运行为 20,297。不同运行均衡点不同，但无闪动、无清零。门禁 15/15。

- 第 131 轮：内容量与控制器收尾（2026-12-13，`BENCHMARK §138` 后续）。
  实测 S1 fit 视角 fps-内容曲线（关 cost cap、钉实例上限）：20k/40k/60k/80k
  ≈60 fps，100k 57、120k 47.9、140k 41.7 ⇒ 真实 60fps 上限约 80–90k 实例。
  修复后的自适应控制器在所有运行中稳定在 36,681（61 fps、无闪动），低于该上限；
  继续提高需要把控制单位从静态 cost 模型换成与测量一致的量（实例/绘制三角），
  属设计改动而非调参。当前：无闪动、61 fps、fit 视角约 26% 内容，室内视角全量 60+。

- 第 132 轮：按“面积/成本”排序激活（默认开；2026-12-13，`BENCHMARK §139`）。
  此前只按投影面积排序，而 cap 以成本为单位；改成 area/cost 等价于
  “在成本预算下最大化覆盖像素”的贪心背包解。`--cost-order` 默认开，
  `--no-cost-order` 回退。实测（离屏运动）：S1 active 59,209 →
  **101,193 / 82,761（两次，+40~71%）**，帧时 2.855 → 2.809 ms，中心覆盖率
  0.9965 不变；1M 管网与 Hospital_mech（cap 未触顶）完全不变。
  `--validate --all-tiles --cost-order` S1 双 PASS。门禁 15/15。

- 第 133 轮：实例单位的工作集控制器（opt-in，2026-12-13，`BENCHMARK §140`）。
  成本模型控制器的均衡只有 S1 的 38,729（实测 60fps 上限 80-90k）。新增
  `--instance-cap-auto`：以硬实例上限为控制量，16 帧 p90，p90<1.02×目标时
  每 30 帧 +3%，>1.10×目标按 target/p90（0.70-0.95）比例收缩，乐观起步，
  同时跳过 cost-cap 逻辑。实测（窗口 30-40s）：S1 最好跑到 74.5k-120.6k
  （avg 60.6-61.1 fps），但有一次只稳定在 35.7k 且最低 33.7 fps；1M
  870k-1.08M；310k 全量。可变性来自启动瞬态，故保持 opt-in。

- 第 134 轮：实例控制器稳定化（opt-in，2026-12-13，`BENCHMARK §140`）。
  固定 2 s 窗口（而非帧数窗口）、每 500 ms 一次确定性步进（>1.10× 目标 −15%，
  <1.02× +3%）、从 maxActive 乐观起步。窗口 30s ×2 实测：S1 **113,481 /
  105,289**（最低 fps 59.4 / 60.0），1M 1.08M / 778k，310k 310k / 287k，
  均 60.9–61 fps。相比 cost-cap 默认的 38,729（S1）提升约 3 倍。
  仍保持 opt-in：作为默认会改变渐进激活时序，从而改变帧哈希基线
  （`0x38b05ac9dc80f813` → `0x2f88a210eb70b5ab`），需先做一次有记录的基线刷新。
  默认路径不变，门禁 15/15。

- 第 135 轮：实例上限控制器转为默认 + 基线刷新（2026-12-13，
  `BENCHMARK §141`）。`--instance-cap-auto` 默认开（`--no-instance-cap-auto`
  回退 cost-cap）。窗口 15s 复测：S1 72,521（61 fps，30s 可达 105–113k）、
  1M 1,077,600（61）、310k 310,000（61）。帧哈希基线
  `0x38b05ac9dc80f813` → `0x2f88a210eb70b5ab`（TAA 固定帧门禁不变），
  README/AGENTS 6.1/BENCHMARK_STANDARD/TODO_REMAINING/task.md 的当前基线引用
  已同步，历史章节保留原值。门禁 15/15。

- 第 136 轮：修复 `--all-tiles` 被实例控制器覆盖（2026-12-13，
  `BENCHMARK §142`）。`--all-tiles` 是“全量参考”，但实例控制器仍每帧改写
  maxActive，导致参考模式只激活约 74.5k/140k。现在 allTiles 时跳过控制器：
  `--all-tiles` 恢复 140,105；默认仍 72,521。另用 id-buffer 5x3 网格核对：
  默认视角没有任何“参考有内容而默认为空”的格子（总和 503 vs 502），
  即缺失的是同一区域内的实例数量，而非大块区域。门禁 15/15。

- 第 137 轮：交互期跳过 SSAO（2026-12-13，`BENCHMARK §143`）。实测 SSAO 成本
  S1 0.24 ms、1M 0.48 ms（--no-ssao 对比），按“交互期可降载”策略在运动时关闭、
  静止恢复。先试过半分辨率 AO + 双线性放大，但 `--ssao-test` 读数变为全 1.0，
  未验证通过，已回退。

- 第 138 轮：AO 改用主流 GTAO（XeGTAO 移植；2026-12-13，`BENCHMARK §144`）。
  从 MIT 许可的 Intel XeGTAO（Jimenez 2016 GTAO）移植核心积分到
  `ssao.comp.glsl`：2 slices × 6 steps、pow2 采样分布、近场衰减、解析弧积分、
  最终 power 2.2；slice 方向经逐像素屏幕切空间映射到世界空间。实测：S1 AO
  成本 0.28 ms（旧 8-tap 0.24）；`--ssao-test` stress_310k mean 0.809
  （旧 0.993，几乎无遮挡）、S1 0.987、1M 0.960，全部 PASS。BC7 门禁颜色常数
  因 AO 进入图像而再次刷新（深度不变）。未移植：深度 MIP、5x5 去噪、
  bent normal、Hilbert/R2 噪声。门禁 15/15。

- 第 139 轮：GTAO 去噪与 SSAO 门禁改进（2026-12-13，`BENCHMARK §145`）。
  新增 3x3 深度感知去噪（`ssao_denoise.comp.glsl` → 第二张 R8，合成与
  `--ssao-test` 读取去噪结果）；5x5 先试过，会过度稀释稀疏 AO，故用 3x3。
  `--ssao-test` 判据由 `mean < 0.995` 改为“最暗像素 < 0.9”（全 1.0 仍失败），
  因为细管场景的 AO 本就稀疏（1M mean 0.998 但 min 0.851）。
  BC7 纹理门禁改为 `--no-ssao` 渲染，颜色常数回到与 AO 无关的
  `0x6cf19c189c37887d`（深度不变）。门禁 15/15。

- 第 140 轮：GTAO 质量档位参数化（2026-12-13，`BENCHMARK §146`）。
  slices/steps 改为 uniform（`--ssao-slices/--ssao-steps`）。S1 实测
  2x6/3x6/2x10/4x8/1x4：AO 成本均约 0.2 ms、min 0.15–0.25、mean 0.987，
  差异在噪声内 ⇒ 保持 2x6 默认，仅保留参数供实验。

- 第 141 轮：AO 合成正确性 + 强度旋钮（2026-12-13，`BENCHMARK §147`）。
  合成 pass 现在把绘制缓冲限制为 attachment 0（此前在 MRT FBO 上全屏乘法，
  normal/velocity 附件会收到未定义值，破坏 TAA）；深度梯度法线在 GTAO 积分前
  朝向观察者。新增 `--ssao-intensity`（0–1，默认 1）：310k min 0.141→0.396→0.569，
  mean 0.809→0.866→0.904（1/0.7/0.5）。门禁 15/15。

- 第 142 轮：GTAO slice 方向符号修正（2026-12-13，`BENCHMARK §148`）。
  `omega` 用屏幕坐标 `(cos,-sin)`（y 向下），而 3D slice 方向却用
  `cos*Tx + sin*Ty`，两者镜像 → 弧积分过度遮挡。用凸立方体做物理检查：
  修正前 min/mean 0.196/0.765（凸体不可能这么暗），修正后 0.914/**0.994**；
  stress_310k mean 0.809→0.982、S1 0.987→0.999。三个门禁模型仍 PASS
  （310k min 0.592）。AO 现在保守而细微，强度可用 `--ssao-radius /
  --ssao-intensity / --ssao-slices / --ssao-steps` 调整。门禁 15/15。

- 第 143 轮：审阅后修复（调度控制器/驱逐/遥测，2026-12-14）。
  审阅 + 实测本机 MX550 全 15 模型后发现并修复：
  ① 实例上限控制器状态是 `main.cpp::run()` 内 `static`，模型切换（HUD /
  `--switch-to`）不重置：310k→1m 后新模型继承旧 cap=190,378，加载卡顿又进 p90
  窗口 → 连砍到 78,400/1M（7.8%）@101 fps。已移入 `ViewerApp` 成员并在
  `modelLoaded` 槽清零（同时清 legacy cost-cap 与 `--render-scale auto` 状态）；
  `--switch-to` 复测：切换后 `[inst-cap] cap=1000000 samples=2`。
  ② 屏内驱逐固定 16 tile/帧：77.5k tiles 资产（均 4 实例/tile）只清 ~2,750 实例/s，
  cap 降到 16,627 时 active 仍 164,200，全程 43 fps。改为按实例预算
  `max(256, gap/30)`/帧（约 0.5 s 消化超 cap 余量）：tinytiles 43→80 fps、
  active 跟随 cap（32,328/32,328）。
  ③ 控制器生长判定由 p90 改 p75（<1.02× 目标），收缩仍 p90（>1.10× 目标）；
  收缩后清空 2 s 窗口（避免旧工作集慢帧导致 4–5 步级联过砍）；新增快速保护：
  最近 12 帧 p90 > 1.5× 目标且距上次决策 ≥200 ms 即 −15%。离屏 10 s：
  1M 均值 58.4→71.6/60.5 fps，tinytiles 43→80，310k 92/88 fps。
  ④ `[sched]` 摘要改打印运行时 `scheduler->hardMaxActive()`/`maxActive()`
  （此前打印 CLI 默认，默认路径恒为 `hardMaxActive=0 maxActive=4000000`）。
  ⑤ `--help` 的 `--lod-proxy-px` 默认 2.0 → 50.0。
  ⑥ 未提交 shadow WIP：`destroyRenderTargets` 补释放 2048² 深度纹理/FBO
  （原每次模型加载泄漏 16 MB；仅存在于本地 WIP 工作区，未随本轮提交）。
  ⑦ 其它：去掉 `[fvm_viewer] active instances=` 摘要里多余的
  `scheduler->update()`（加 `tileBucketCount()`）；`setTileLoadPriority/Order`
  按 `orderVersion()` 缓存、免每帧 T 大小拷贝；`setTileCoverage/Drawn` 改
  resize+memcpy；删只在 `FVM_EVICT_DEBUG` 维护、回收时 grace 恒 0 的
  `_lastVisibleTime` 死代码。门禁 **20/20 PASS**、frame-hash
  `0x38b05ac9dc80f813` 不变（门禁走 `--all-tiles`，旁路控制器）。

- 第 144 轮：剔除 dispatch 规模自适应 + 静态 tile mask 复用（2026-12-15，
  `BENCHMARK §150`）。审阅 77.5k-tile 资产（`stress_310k_tinytiles`，tileSize=4）
  发现两处 GPU 剔除热点：
  ① tile 路径按 `tileCount × ceil(tileSize/128)` 派发 128 线程工作组，
  4 实例/tile 时变成 9.9M 线程处理 310k 实例（32× 过订阅），
  `gpu-cull-p2` 1.15 ms（303-tile 资产 0.15 ms）。新增 `uFlatDispatch`：
  `tileSize < 128` 时改每线程一实例的 flat dispatch，tile 门控由 `inst.tileId`
  逐线程完成；`FVM_NO_FLAT_CULL=1` 可回退。
  ② 静态相机时金字塔已复用但 tile 测试仍每帧重跑。新增 mask 缓存（键 =
  精确 viewProj + `_hizBuildSeq`，`FVM_NO_TILE_MASK_CACHE=1` 可回退）；
  `reset.comp.glsl` 不再清零 `tileVisible`（两个 tile pass 本就全量写），
  scheduler 的 mask/coverage 快照只在 tile pass 真正执行时复制。
  同轮附带：coverage/drawn 仅随新 mask 同步、unchunked 池跳过
  `tileIoPending` 探针、离屏路径跳过多余的 default-FB clear。
  实测（tinytiles，10 s，离屏默认）：`gpu-cull` 1.618 → **0.575 ms**、
  `gpu-cull-p2` 0.947 → **0.343 ms**；fps 79.1 → 83.8–84.6，同时
  active 32,328 → 48,056–57,524（空闲 GPU 时间被控制器换成了内容）。
  310k：`gpu-cull-p2` 0.076 → 0.077（本已正确派发），无回归。
  门禁 **20/20**、frame-hash `0x38b05ac9dc80f813` 不变；validate 三模型双 PASS。
  教训：头文件在编译中途被修改会产生混合布局目标文件（0xC0000005），
  改头文件后必须干净重建。

- 第 145 轮：IBL 环境图 + 环境背景（2026-12-15，`BENCHMARK §151`）。
  不引入第三方解码器/资源：
  - 4 个确定性程序化全景预设（studio / sunset / overcast / night，
    1024×512 线性 HDR，z-up），另支持 Radiance `.hdr`（RGBE，扫描线 RLE 与
    flat 两种编码）任意等距柱状图；`--env <preset|file.hdr>`。
  - 漫反射：环境图在 CPU 投影为三阶 SH（π / 2π/3 / π/4 频带卷积，与原
    程序化天空同约定），填入既有 `uSh`；默认场景加载 `--env studio`
    （`--env none` 可回退到原天空 SH + 纯色背景）。
  - 镜面：`env_prefilter.comp.glsl` 生成 128² / 6 mip 的 GGX 预滤波 cubemap
    （48 样本，粗糙度 = level/(mips−1)），`env_brdf.comp.glsl` 生成 128²
    RG16F split-sum BRDF LUT（64 样本）；片元按材质粗糙度 `textureLod` +
    `F0*A+B`。
  - 背景：场景后全屏三角形，`glDepthFunc(GL_EQUAL)` 只在深度 1.0 处采样
    等距柱状图（不写深度），同时写仅含旋转项的 velocity 供 TAA；色调映射与
    几何一致。
  - HUD Statistics 增加 Environment 下拉与 Sky bg 复选框；`--no-env-bg`
    只保留 IBL 光照、关闭天空背景。环境状态属于 Pipeline，模型切换后重放。
  - 证据（MX550 离屏）：stress_310k `--all-tiles` 四个预设深度哈希均
    `0x38b05ac9dc80f813`（天空不写深度），颜色各异（none
    `0x4b31908c0e9dd5e7`、studio `0x76164ac5a0210b47`、sunset
    `0x641d1749e9c4257d`、overcast `0xd87ffee5a50ec762`、night
    `0x9cbd24358fe5e8c3`）；`--validate --all-tiles --env studio` 双 PASS；
    自建 64×32 `.hdr` 加载成功（color `0x60932e5604167a39`、深度不变）。
    成本：ferrari 3 s 配对 349→325 fps（p50 2.76→3.02 ms，+0.26 ms）；
    stress_310k 10 s 默认路径维持帧目标（控制器以内容换取片元成本）。
    门禁新增 env-ibl / env-default / env-background / validate env 四项，共
    **24/24 PASS**；默认（studio）深度哈希 `0x38b05ac9dc80f813` 不变，BC7
    颜色常数更新为 `0x6d46fe4b460d7fa2`（`--env none` 时仍为
    `0x6cf19c189c37887d`，纹理基线 `0xeb3b18b262477d61`）。

- 第 146 轮：重复模型清理 + 转换器纹理加载集成（2026-12-15）。
  清理：`assets/models/stanford-bunny.fbx` 与 `stanford-bunny_big.fbx`
  SHA-256 完全相同 → 删前者；删除过期 `build/Release/r7_baseline/`（旧 r6
  ferrari FVM/CSV/旧 exe）。
  纹理：转换器外部贴图查找加回退 `<fbx目录>/textures/<basename>`（FBX 常引用
  另一台机器的项目树路径）；新增 `--texture-max-size <n>` 盒式降采样。
  从 radishface/Sponza（CC0-1.0）取回 sponza 引用的 24 张 SponzaHDRP 漫反射
  `.tif`（`assets/models/textures/`，gitignored，~250 MB；
  `Column_A_Diffuse_B.tif` 用仓库的 `Column_A_Diffuse.tif`），
  `fbx2fvm --texture-max-size 512` 重转 `assets/output/sponza_modular.fvm`：
  `decoded=24 external=24 table=24`、16.2 MB、`[tex] materialEntries=3
  textureEntries=25 active=1 layers=[24/24,0/0]`、`--validate --all-tiles`
  双 PASS（217/216），605–618 fps。其余真实资产无可用贴图
  （ferrari/hitos/synth 无纹理节点；oulu 内嵌负载 WIC 拒绝 `0x88982f60`）。
  门禁 24/24。

## 7. Git workflow

- Remote `origin` = `https://github.com/trianglestrip/MixModelViewer.git`.
- HTTPS push can fail with `send-pack: unexpected disconnect`; fall back to
  SSH: `git push git@github.com:trianglestrip/MixModelViewer.git <branch>`
  (`~/.ssh/id_ed25519` is configured for the `trianglestrip` account).
- Always verify the remote actually contains the commit after pushing
  (`git ls-remote` or the GitHub API), not just that the push command exited 0.
- Do not push without explicit approval from the user.
