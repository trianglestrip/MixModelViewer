# task.md - 调度/功能任务记录（节选）

> 以 60fps 稳定为前提；验证以 gates/hash 为准；C++ 改动后需真实编译 Release。
> 基线（2026-12-14 实测）：`python tools/run_gates.py` = 20/20 PASS（另 2 项资产缺失 SKIP），
> frame-hash `0x38b05ac9dc80f813`（stress_310k，offscreen `--all-tiles` 路径；TAA/SSAO 已默认开启，
> 实例上限控制器已默认）。BENCHMARK §141 的 `0x2f88a210eb70b5ab` 已被 §142 的 `--all-tiles` 修复取代。
> 调度说明见 `docs/SCHEDULING.md`（含对照 Navisworks 与代码级分析）。

## 0) 同步状态（2026-12-11）

- [x] `git fetch origin` + merge `origin/main`（18 个提交：resize、TAA 稳态/variance clipping、
      TAA/SSAO 默认开启、IBL、specular AA、cost-cap 死锁修复、operator 修复、HUD 紧凑化）。
- [x] 本地 6346c5e「精确像素框选」内容保留（合并冲突 `src/gpu/pick_target.h` 手解决：
      同时保留 `resize/readSubRegion` 与上游 `setViewportSize`）。
- [x] 上一轮未提交的 WIP 已恢复并提交：纹理 zlib 压缩（`--no-texture-compress` 回退）、
      调度器使用未抖动 viewProj（TAA 不再强制每 2 帧重排）。
- [x] 几何 slab 命令修补冲突取上游模板方案（`_slabCmdTemplate`，§85），弃用本地旧 8 字节写法。
- [x] Release 编译通过；门禁 10/10 PASS。

## 6) 文档/收尾
- [x] `docs/TODO_REMAINING.md` 更新（含调度差距清单）
- [x] `docs/SCHEDULING.md` 新增/整合（调度现状 + 对照 Navisworks）
- [x] `docs/SCHEDULING_REVIEW.md` 指向整合文档
- [x] `docs/ARCHITECTURE.md` 增加调度文档引用
- [x] `docs/BENCHMARK.md` / README 按需保持（新增 §92 纹理 zlib、§93 TAA 抖动与重排）

## 7) 调度对齐 Navisworks（单点维护）
- 待办与排期以 **`docs/TODO_REMAINING.md` → “Scheduling gaps vs Navisworks (analysis)”** 为唯一权威列表。
- 本节仅作索引：如需勾选/调整，请同步修改上述 TODO 小节（避免多处漂移）。

## 8) 拉取后仍开放的真实缺口（来自 `docs/TODO_REMAINING.md`）

- 纹理：仅 base-color/diffuse；UV set 0；无 ASTC（NVIDIA 桌面不暴露）；转换侧 BC1/BC7 编码未做。
- 驻留：大资产 cap 已验证（S1 315 MB / GNI 221 MB，512MB/1GB/2GB PASS）；auto-slab 计入 UV 槽位，并在会 thrash 时跳过（保留全量几何）；仍为 chunk 粒度（未做单几何 submesh 分片）；后台 DMA worker 已实测无收益并回退。
- 场景图：已有显式 `node_chain` 层次与子树操作；更丰富层级元数据未做。
- 调度：策略 B 与 cap-rotate 已闭环（60fps/11 门禁）；屏幕中心次键已落地（`--no-center-priority` 回退）；benchmark 标准 + 工具 + 基线已建立（`BENCHMARK_STANDARD.md`、`bench/baseline_rtx2060s.json`）。

## 验证记录（保留历史示例）
- 2026-12-12：大资产 VRAM cap 验证 + auto-slab 计费/防 thrash 修正（`docs/BENCHMARK.md` §94）。
- 2026-12-12：策略 B 帧预算可见驱逐（S1 窗口 60.1–60.4 fps）+ cap-rotate 门禁（§96）；门禁 11/11 PASS。
- 2026-12-13：实例上限控制器转为默认（S1 窗口约 105k 内容 @60fps，`BENCHMARK §140`），
  帧哈希基线刷新为 `0x2f88a210eb70b5ab`；门禁 15/15 PASS。
- 2026-12-11（拉取后）：`cmake --build F:/MixModelViewer/build --config Release` 通过；
  `python tools/run_gates.py` => 10/10 PASS（当时基线）；
  纹理门禁 ext/emb/raw 颜色哈希一致 `0xf739266a87724b7b`。
- 2026-12-07：曾执行 `cmake --build ... --config Release`（本机路径）与 `python tools/run_gates.py` => 7/7 passed，frame-hash `0xbd2e4a53a1eed5a6`（历史基线，已被 TAA/SSAO 默认开启替换）。
- 示例：`fvm_viewer.exe assets/output/stress_310k.fvm --benchmark 2 --all-tiles --no-hud --geom-residency-test` 历史记录出现 `geom-residency PASS`、约 60.5 fps（以 `docs/BENCHMARK.md` 当日条目为准）。
