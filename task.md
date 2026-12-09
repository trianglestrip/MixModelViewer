# task.md - 调度/功能任务记录（节选）

> 以 60fps 稳定为前提；验证以 gates/hash 为准；C++ 改动后需真实编译 Release。
> 基线：`python tools/run_gates.py` = 7/7 PASS，frame-hash `0xbd2e4a53a1eed5a6`（stress_310k，offscreen 默认路径）。
> 调度说明见 `docs/SCHEDULING.md`（含对照 Navisworks 与代码级分析）。

## 6) 文档/收尾
- [x] `docs/TODO_REMAINING.md` 更新（含调度差距清单）
- [x] `docs/SCHEDULING.md` 新增/整合（调度现状 + 对照 Navisworks）
- [x] `docs/SCHEDULING_REVIEW.md` 指向整合文档
- [x] `docs/ARCHITECTURE.md` 增加调度文档引用
- [x] `docs/BENCHMARK.md` / README 按需保持

## 7) 调度对齐 Navisworks（单点维护）
- 待办与排期以 **`docs/TODO_REMAINING.md` → “Scheduling gaps vs Navisworks (analysis)”** 为唯一权威列表。
- 本节仅作索引：如需勾选/调整，请同步修改上述 TODO 小节（避免多处漂移）。

## 验证记录（保留历史示例）
- 2026-12-07：曾执行 `cmake --build ... --config Release`（本机路径）与 `python tools/run_gates.py` => 7/7 passed，frame-hash `0xbd2e4a53a1eed5a6`。
- 示例：`fvm_viewer.exe assets/output/stress_310k.fvm --benchmark 2 --all-tiles --no-hud --geom-residency-test` 历史记录出现 `geom-residency PASS`、约 60.5 fps（以 `docs/BENCHMARK.md` 当日条目为准）。
