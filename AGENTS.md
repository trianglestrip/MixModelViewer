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

## 6. 当前状态（2026-12-03，第 4 轮，端到端验证）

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
  PARITY_ROADMAP）已全部中文化；PARITY_ROADMAP 新增 4.3「CPU 软件遮挡剔除
  （Navisworks 式对照实现）」P1 工作项。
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
- 已知限制：
  - GL 上下文运行在 Intel iGPU；目标 GPU 数据须在 RTX 2060 / Quadro RTX 6000
    实测——尤其是 tile 剔除结论（BENCHMARK 9.6），Intel 驱动表现出 legacy
    路径没有的每工作组开销。
  - `nvidia-smi` 的 GPU 利用率/显存描述的是 MX550 而非实际渲染设备，报告为
    不可用；Intel 驱动的 GL_ATI_meminfo 对 VBO 分配不敏感，以精确 GL 缓冲
    字节为权威指标。
  - 实例变换仅取平移：节点旋转/缩放未进入 `InstanceRecord.q/scale`
    （ferrari 类部件带旋转的模型会错位），蒙皮按 bind pose。
  - 尚无材质支持（bindless 材质表在 backlog）。
  - iGPU 单次基准方差 ±10-15%；采用 BENCHMARK 9.3 的交错 3 次取中位数协议。
  - 转换器 mesh conditioning / 几何去重（PARITY_ROADMAP 3.2/3.3）与 CPU
    软件遮挡剔除（4.3）是下一个 P1 项。

## 7. Git workflow

- Remote `origin` = `https://github.com/trianglestrip/MixModelViewer.git`.
- HTTPS push can fail with `send-pack: unexpected disconnect`; fall back to
  SSH: `git push git@github.com:trianglestrip/MixModelViewer.git <branch>`
  (`~/.ssh/id_ed25519` is configured for the `trianglestrip` account).
- Always verify the remote actually contains the commit after pushing
  (`git ls-remote` or the GitHub API), not just that the push command exited 0.
- Do not push without explicit approval from the user.
