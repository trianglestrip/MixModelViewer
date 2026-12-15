# fvm_viewer

GPU-driven viewer for converted `.fvm` models (OpenSceneGraph + OpenGL 4.6). See `AGENTS.md` for build/run and `docs/` for architecture/benchmark/roadmap.

> **当前状态（2026-12-15 实测）**：`python tools/run_gates.py` = **24/24 PASS**
> （另 2 项因资产缺失 SKIP），frame-hash `0x38b05ac9dc80f813`（stress_310k，offscreen
> `--all-tiles` 路径）。BENCHMARK §141 记录的 `0x2f88a210eb70b5ab` 已失效：§142 修好
> `--all-tiles` 不再被实例上限控制器覆盖后，门禁回到全量激活路径。
> 默认开启：TAA / SSAO / IBL（环境图 studio + 天空背景）/ cost-budget /
> alpha-blend；Edges/MSAA 默认关。
> 本机 GL renderer = NVIDIA MX550 2 GB（`bench/baseline_rtx2060s.json` 等 fps 表为上游
> RTX 2060 SUPER 机器所测，本机不可复现）。当前 benchmark 快照见
> `docs/BENCHMARK.md §95`。

## 测试模型集（`assets/output`）

`.fvm` 由 `fbx2fvm` 从 `assets/models/` 的 FBX 生成，并被 `.gitignore` 忽略，因此
每个工作副本的模型集可以不同。下表是 `docs/BENCHMARK.md` 数字所依据的**标准集**
（上游 RTX 2060 SUPER 机器），本机实际内容见其后一节。

| 系列 | 保留 | 大小 |
|---|---|---:|
| stress | stress_10m / stress_310k | 1714.9 / 81.9 MB |
| S1 (IFC) | S1_Combined | 315.4 MB |
| pipe network | pipe_network_1m / pipe_network_359k（门禁） | 288.7 / 60.7 MB |
| GNI BIM | GNI_Model6_Complex | 220.9 MB |
| Hospital | Hospital_mech | 73.3 MB |
| Revit | Revit_Prefab_Concrete | 65.2 MB |
| 其他 | Holter_Tower、Viadotto_Acerno、occlusion_walls_proxy（门禁）、Dordrecht_Underground、City_BGT、DigitalHub_SAN | 35.9 / 34.9 / 22.1 / 20 / 18.2 / 13 MB |

压力测试另用 `build/verify/stress_tinytiles.fvm`（77,500 tiles，310k 实例）。

### 本机当前模型集（2026-12-14 实测，15 个 `.fvm`）

| 类别 | 模型（MB） |
|---|---|
| 压力 / 合成 | stress_1m (247.4)、synth_terrain_scan (127.8)、stress_310k_tinytiles (104.9)、stress_310k (52.4)、stress_multigeom (10.7)、synth_mechanical_assembly (4.8)、synth_city_blocks (0.9) |
| 真实资产 | ferrari (24.1)、s1_architectural (18.3)、hitos_hospital (16.5)、sponza_modular (16.2，带 24 张贴图)、oulu_BLOCK5_building3 (2.8)、stanford-bunny_big (1.9) |
| 门禁 / 冒烟 | occlusion_walls_proxy (1.4，门禁)、test10 (0.0025，10 实例冒烟件) |

`assets/output/fixtures/` 另有纹理门禁夹具（`textured_*`、`ferrari_split_tiny`）。

**门禁影响**：本机缺 `pipe_network_359k.fvm` 与 `build/verify/stress_tinytiles.fvm`，
故 `run_gates.py` 的 `validate pipe_network_359k` 与 `cap-rotate-test` 两项 SKIP，
实际执行 20 项全部 PASS。

## 当前实现：调度流程（Progressive / GPU-driven）

下面描述当前代码里的实际调度链路（`src/viewer/main.cpp`、`src/viewer/budget_controller.cpp`、`src/gpu/pipeline.cpp` 的 `ProgressiveScheduler` / cull / render）：

```mermaid
flowchart TD
    A[帧开始\nFrame loop] --> B[相机/输入更新\norbit/pan/zoom/fly]
    B --> C[构建 view-projection + frustum\nTileScheduler::setViewProjection]
    C --> D[BudgetController 计算本帧预算\nAIMD on gpu draw+cull median\n目标帧时间来自 --target-fps/1000/fps]

    D --> E{交互状态?}
    E -->|导航中 backfill=false| F[仅给可见优先级的 tile 消费预算\n不回填离屏]
    E -->|空闲 backfill=true| G[允许回填剩余 tile\n按优先级继续流式加载]

    F --> H[ProgressiveScheduler::update]
    G --> H

    H --> I[重排触发判断\n首次/无序/视点移动超过场景对角线5%]
    I -->|需要| J[计算每 tile 优先级 P=f(D,A,V)\nV: 视锥可见\nA: 投影屏幕面积像素\nD: 角尺寸/距离兜底]
    I -->|不需要| K[复用现有 tileOrder]
    J --> L[按优先级排序 tileOrder]
    K --> L

    L --> M[Hi-Z 遮挡提示(可选)\nsetTileOcclusionMask 来自上一帧 tileVisible 回读]
    M --> N[预算激活遍历\n每帧从头扫 tileOrder\n已激活只检查不计预算]
    N --> O{有遮挡 mask?}
    O -->|否| P[单 pass: 按优先级激活]
    O -->|是| Q[2-pass 调度\nPass1: mask可见 tile\nPass2: mask遮挡但未丢弃的 candidate tile]
    P --> R[激活 tile: 记 Resident\nactiveInstances/activeTiles 增加]
    Q --> R

    R --> S[预算消耗\n默认按三角形等价成本\n--no-cost-budget 回退实例数]
    S --> T{超过 maxActive?}
    T -->|否| U[保留工作集]
    T -->|是| V[驱逐 off-frustum tile\noverCap/hard 时 grace=0 立即回收\n在屏 tile 保护防 popping\n更新 Residency=Evictable]

    U --> W[预测性预取 PrefetchVirtualMemory\n最多8个未激活 tile 的实例范围\n标记 Prefetched]
    V --> W

    W --> X[输出 tileActivation/active set]
    X --> Y[GPU Cull Pass\nTileCull + InstanceCull compute]
    Y --> Y1[视锥剔除\n实例 AABB/球与 frustum]
    Y --> Y2[可见性/激活检查\ntileActivation + tileVisible]
    Y --> Y3[Hi-Z 遮挡测试(可选)\n上一帧深度金字塔]
    Y --> Y4[LOD 代理判定(可选)\n交互期小屏幕占比走 proxy]
    Y1 --> Z[写 compact visible list\n原子计数 + indirect command]
    Y2 --> Z
    Y3 --> Z
    Y4 --> Z

    Z --> AA[Render Pass\n单次/分段 MDI]
    AA --> AB[可选 Depth Prepass\n同 MDI 填深度后 LEQUAL 着色]
    AA --> AC[主着色 PBR]
    AC --> AD[可选 Edges/Proxy/SSAO/MRT]
    AD --> AE[Present / Readback]
    AE --> AF[Hi-Z depth pyramid 更新\n供下一帧 tile/instance 遮挡]
    AE --> AG[tileVisible 回读 8槽\n供下一帧调度 mask(仅重排/候选 rescue)]
    AF --> A
    AG --> A
```

## 各阶段说明

### 1. 预算控制（`BudgetController`）
- 输入：最近 8 帧 GPU draw+cull 时间中位数。
- 策略：AIMD（超预算降、低于死区升），死区按 `1000/targetFps` 换算（默认 60fps）。
- 作用：控制“每帧新激活多少实例/成本”，而不是丢弃已激活几何（避免导航时消失）。

### 2. 优先级排序（`ProgressiveScheduler::setViewProjection/update`）
- 优先级：`P = f(D, A, V)`。
  - `V`：视锥可见性（AABB p-vertex / frustum 测试，离屏优先级为 0）。
  - `A`：投影屏幕面积（像素）优先，优先加载“更占画面”的 tile。
  - `D`：距离/角尺寸兜底（无投影信息或 tie-break）。
- 重排：首次、无序、或相机移动超过场景对角线 5% 时重排。

### 3. 激活（单调渐进）
- 激活掩码单调：已激活 tile 不会因换视角而取消（除非进入 eviction）。
- 每帧从 tileOrder 头开始扫描，只把“新 tile”计入预算。
- 导航中（`backfill=false`）遇到离屏优先级 tile 可停止，优先保障当前视野；空闲时 backfill 补齐。

### 4. Hi-Z 遮挡提示与两阶段候选（调度侧）
- Hi-Z `tileVisible` 回读作为**排序提示**，不是硬丢弃。
- 有 mask 时走两 pass：先激活可见 tile，再激活被 mask 的 tile（candidate）。
- 因此遮挡误判不会永久饿死；下一帧 mask 变为可见时会被自然 rescue（pass 1 重新拾取）。

### 5. 工作集上限与驱逐
- `maxActive` 限制活跃实例数。
- 超上限时回收离屏 tile；`overCap/hardMaxActive` 下 grace=0 立即回收（避免运动时 cap 失效）。
- 在屏 tile 受保护，避免 popping（这也意味着全在屏时 active 可能高于 cap）。

### 6. 预测性预取与驻留状态
- 对即将激活的 tile 做 Win32 `PrefetchVirtualMemory`（最多 8 个范围），降低 mmap 首次触页抖动。
- 维护 per-tile residency 状态：`Unloaded / Prefetched / Resident / Evictable`（调度侧状态机）。

### 7. GPU 剔除与绘制
- Cull：tile/实例视锥剔除 + Hi-Z（可选）+ LOD proxy 判定（可选）+ 选择隔离（可选）。
- 输出：compact visible 列表与 indirect command。
- Draw：`glMultiDrawElementsIndirect`；可选 depth prepass、edges、proxy、SSAO、MRT（`--mrt` 输出 normal/velocity）。

## 关键开关（与调度相关）

- `--max-active <n>` / `--hard-max-active`：工作集上限与严格回收。
- `--cost-budget`（默认开）/ `--no-cost-budget`：按三角形等价成本消耗预算。
- `--target-fps <fps>`（默认 60）：预算控制目标帧率。
- `--no-hiz`：关闭 Hi-Z（也会关闭遮挡提示来源）。
- `--lod-proxy-px <px>`：交互期小对象代理阈值（默认 50.0，`--no-lod-proxy` 关）。
- `--env <studio|sunset|overcast|night|file.hdr>`：IBL 环境图（漫反射 SH +
  split-sum 镜面 + 天空背景）；默认 `studio`，`--env none` 回退到旧的程序化
  SH 环境光 + 纯色背景；`--no-env-bg` 关闭天空只保留光照。
- `--no-taa` / `--no-ssao` / `--no-ibl`：关闭默认开启的 TAA、SSAO、IBL。
- `--no-alpha-blend` / `--edges` / `--msaa`：透明、特征边、MSAA（后两者默认关）。
- `--offscreen-targets` / `--depth-prepass` / `--mrt`：渲染目标与预处理链路（MRT 默认随 TAA 开）。

## CLI (selected, dev)

- `--validate --all-tiles` : correctness gate (cull-outputs + hide-instance)
- `--inst-residency-test` : instance chunk residency/LRU test (use with `--instance-pool-slots N`, `--chunk-load-budget N`)
- `--geom-residency-test` : geometry VBO/EBO evict+reload residency test
- `--vram-budget-mb N` / `--vram-budget-auto` : VRAM budget (auto uses NVX 60% available); caps the instance pool and (when viable) enables the geometry slab LRU
- `--geom-slab-slots N` / `--geom-slab-chunk-geoms M` : explicit chunked geometry slab (LRU)
- `--chunk-load-budget N` : per-frame instance-chunk upload budget (defer missing chunks)
- `--hiz-retest` / `--hiz-retest-max N` : Hi-Z rejected-tile second-pass retest (default off)
- `--hiz-rescue` : pass-1 depth rebuild + rescue redraw (default off; measured no gain)
- `--offscreen` : pbuffer 离屏上下文（不弹出窗口、无 HUD/输入）；深度哈希与窗口模式一致
- `--taa` / `--no-taa` : temporal AA (default on; enables MRT/offscreen). MSAA is disabled while TAA is on
- `--ssao` / `--no-ssao` / `--ssao-radius <m>` : SSAO (default on, radius 0.6 m)
- `--ibl` / `--no-ibl` : SH image-based ambient lighting (default on)
- `--display shaded|edges|wireframe|mono` : display mode
- `--edges` / `--msaa` / `--msaa-samples N` / `--backface` : optional render features (default off)
- converter: `fbx2fvm ... [--no-texture-compress] [--texture-bc1] [--texture-bc7]` : zlib (default), BC1 or BC7 mode-6 texture payloads
- `--fog <start> <end>` / `--fog-color` / `--no-fog` : distance fog
- `--clip-axis x|y|z` / `--clip-value` / `--clip-invert` : axis-aligned section plane
- `--bg <r> <g> <b>` / `--light-dir` / `--light-intensity` : background and key light
- `--select-node-id N` / `--hide-node-id N` / `--isolate-node-id N` : scene-graph node ops
- `--scene-graph-test --select-node-test --node-ops-test` : scene-graph gates
- `--box-select-test x0 y0 x1 y1` : exact pixel box selection gate
- `--center-priority` / `--no-center-priority` : screen-center secondary key within projected-area buckets (default on)
- `--center-coverage <f>` : central fraction used by the `center=` coverage telemetry (default 0.5)
- `--foveated-defer` / `--foveated-cone <f>` : defer non-central tiles while navigating (opt-in; no measured gain)
- `--cap-rotate-test` : cost-cap rotation probe (manual)
- `--switch-to <model> --after <s>` : headless HUD-load path for CI

当前 model 集 benchmark 摘要（离屏 3 s，默认设置）：

| 模型 | fps | p50/p95 ms | active |
|---|---:|---:|---:|
| stress_310k | 150.8 | 6.22 / 20.6 | 310,000 |
| pipe_network_1m | 112.5 | 6.45 / 41.4 | 1,077,600 |
| stress_10m | 131.2 | 4.77 / 29.0 | 778,240 |
| S1_Combined（全量 active，`--no-cap-evict-visible`） | 52.0 | 21.40 / 22.68 | 140,105 |
| GNI_Model6_Complex | 267.6 | 3.11 / 6.5 | 920 |
| Hospital_mech | 216.2 | 3.63 / 14.5 | 19,670 |
| Revit_Prefab_Concrete | 366.8 | 2.07 / 6.4 | 5,624 |
| occlusion_walls_proxy | 291.9 | 2.77 / 7.5 | 120,000 |
| stress_tinytiles (77.5k tiles) | 111.6 | 8.08 / 20.7 | 310,000 |

窗口 + Present（60 Hz）：stress_310k 60.5 fps、pipe_network_1m 60.5 fps、
S1_Combined **60.1–60.4 fps**（策略 B：帧预算超限时按优先级驱逐屏内低优先级
tile；整模全览显示约 90–97k/140k 实例、35.5M/59.9M 三角，p95 17.5 ms；
`--no-cap-evict-visible` 回退旧行为 56.4 fps）。完整数据见
`docs/BENCHMARK.md §95–§97`；benchmark 标准与工具见
`docs/BENCHMARK_STANDARD.md` / `tools/bench_standard.py`。
