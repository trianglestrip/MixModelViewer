# fvm_viewer

GPU-driven viewer for converted `.fvm` models (OpenSceneGraph + OpenGL 4.6). See `AGENTS.md` for build/run and `docs/` for architecture/benchmark/roadmap.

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

    R --> S[预算消耗\n默认按实例数\n--cost-budget 时按三角形等价成本]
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
- `--cost-budget`：按三角形等价成本消耗预算。
- `--target-fps <fps>`：预算控制目标帧率。
- `--no-hiz`：关闭 Hi-Z（也会关闭遮挡提示来源）。
- `--lod-proxy-px <px>`：交互期小对象代理阈值。
- `--offscreen-targets` / `--depth-prepass` / `--mrt`：渲染目标与预处理链路。

## CLI (selected, dev)

- `--validate --all-tiles` : correctness gate (cull-outputs + hide-instance)
- `--inst-residency-test` : instance chunk residency/LRU test (use with `--instance-pool-slots N`, `--chunk-load-budget N`)
- `--geom-residency-test` : geometry VBO/EBO evict+reload residency test
- `--vram-budget-mb N` / `--vram-budget-auto` : VRAM budget (auto uses NVX 60% available); caps instance pool
- `--chunk-load-budget N` : per-frame instance-chunk upload budget (defer missing chunks)
- `--hiz-retest` / `--hiz-retest-max N` : Hi-Z rejected-tile second-pass retest (default off)
- `--offscreen` : pbuffer 离屏上下文（不弹出窗口、无 HUD/输入），用于后台/CI 测试；深度哈希与窗口模式一致
- `--taa` : minimal TAA resolve (default off; enables MRT/offscreen)
- `--select-node-id N` / `--hide-node-id N` / `--isolate-node-id N` : scene-graph node ops
- `--scene-graph-test --select-node-test --node-ops-test` : scene-graph gates
