# Benchmark Standard (fvm_viewer)

Status: 2026-12-12. This document defines **how** benchmark numbers are produced
and when a change is accepted. `docs/BENCHMARK.md` records results; this file
records the protocol. The tool is `tools/bench_standard.py`.

## 1. Two regimes, never mixed

| regime | command shape | use | acceptance |
|---|---|---|---|
| **interactive** | window + Present, 1280x720, 60 Hz, default features (TAA/SSAO/IBL on) | 60 fps stability, scheduling/residency feel | **yes, the only acceptance regime** |
| **throughput** | `--offscreen --all-tiles` (no Present) | render-path optimization, regression localization | no (diagnostic only) |

Rationale: the window is vsync-capped at 60 fps while offscreen can reach
150-360 fps; `--all-tiles` disables the scheduler caps, so it does not represent
the interactive path. Never compare numbers across the two regimes.

## 2. Model tiers

| tier | models | cadence |
|---|---|---|
| **A** (every change) | stress_310k, occlusion_walls_proxy, pipe_network_359k, S1_Combined, pipe_network_1m | every iteration |
| **B** (weekly/release) | stress_10m, GNI_Model6_Complex, Hospital_mech, Revit_Prefab_Concrete, City_BGT, Dordrecht_Underground, Holter_Tower, Viadotto_Acerno, DigitalHub_SAN | weekly |
| **C** (targeted) | textured fixtures, ferrari_split_tiny, geom-slab assets | on demand |

Every run records the model **SHA-256** and byte size. Assets have been
re-converted before (stress_310k 52.5 -> 81.9 MB), so unlocked historical
numbers are not comparable.

## 3. Scenarios

| scenario | arguments | duration | repeats |
|---|---|---|---|
| `window-static` | window, fit view, default features | 2 s warm-up + 10 s measure | 3 |
| `window-motion` | window, `--motion-test` (orbit/pitch/zoom script) | 10 s | 3 |
| `offscreen-throughput` | `--offscreen --all-tiles` | 3 s | 3 |
| `window-static-pinned` | `--hard-max-active --max-active N` (tool: `--pinned-active N`) | 10 s | 3 |
| `budget` | `--vram-budget-mb 512/1024/2048`, 128 MB pressure + `--geom-residency-test` | 3 s | 2 |
| `correctness` | `--validate --all-tiles`, `--frame-hash`, `tools/fvm_bounds_test.py`, `tools/run_gates.py` | every change | 1 |

## 4. Hard thresholds (tier A acceptance)

| metric | window-static | window-motion |
|---|---|---|
| fps (median of repeats) | **>= 59.5** | **>= 58.0** |
| p50 frame time | <= 16.9 ms | <= 17.5 ms |
| p95 frame time | <= 17.6 ms | <= 20.0 ms |
| p99 frame time | <= 33 ms | <= 50 ms |
| frames > 33 ms | < 1% | < 2% |
| **coverage** at equal fps | active instances and drawn triangles >= baseline x 0.95 (checked only with `--pinned-active`: the strategy-B equilibrium moves 2x between runs) | same |
| gl-buffer | <= baseline x 1.05 | same |
| correctness | validate double PASS, deterministic hash equal, gates 11/11 | same |

Scheduling changes must report **both** curves:
1. fps at fixed active/drawn;
2. active/drawn at fixed fps (the capacity curve).

The coverage rule exists so "60 fps by drawing less" cannot pass.

## 5. Statistics and environment

- Same machine/GPU/driver/resolution (1280x720)/refresh rate; record the
  `GL_RENDERER` string (this machine: NVIDIA RTX 2060 SUPER).
- Release build; record build commit, asset SHA-256 and all flags
  (TAA/SSAO/IBL/alpha/edges/MSAA/cost-cap/slab).
- Warm-up >= 2 s (shader compile, page cache), then measure; repeats = 3,
  report median plus min/max.
- No cross-GPU comparisons: baselines are per GPU (`bench/baseline_<gpu>.json`).
- Close other GPU work; do not re-convert assets mid-run.

## 6. Report schema

`bench/last_run.json` (from `tools/bench_standard.py`):

```json
{
  "schema": 1,
  "generated": "2026-12-12T...",
  "repeats": 3,
  "extra_flags": [],
  "models": {
    "S1_Combined.fvm": {
      "sha256": "...",
      "bytes": 330720000,
      "scenarios": {
        "window-static": {
          "fps": 60.3, "p50": 16.6, "p95": 17.6, "p99": 19.8,
          "active": 72521, "drawn": 27028432, "validate": "PASS",
          "repeats": [ { "...": "per-run records" } ]
        }
      }
    }
  }
}
```

Baseline file: `bench/baseline_rtx2060s.json`, updated only for a documented
quality/feature change, and accompanied by a `BENCHMARK.md` section.

## 7. Known pitfalls (encoded as rules)

- Present/pbuffer tails dominate the p95 of 10M/1M; the scheduler cannot remove
  them. Report `draw`/`cull`/`swap` separately.
- TAA/SSAO default-on changed every baseline after round 90; always record flags.
- Opt-in scheduling flags (`--foveated-defer`, `--no-center-priority`) must be part
  of the recorded flags; their effect is only measurable with `--pinned-active`.
- Strategy B (visible eviction) displays a subset of geometry: always report
  `active`/`drawn`/`evictedTotal` next to fps.
- Single-run noise is +/-10% on this machine; repeats are mandatory.
- Asset or GPU drift is more common than a code regression; check SHA and
  `GL_RENDERER` first.

## 8. Current baseline snapshot (2026-12-12, RTX 2060 SUPER)

| scenario | model | result |
|---|---|---|
| window-static | stress_310k | 60.5 fps, p50 16.64 |
| window-static | pipe_network_1m | 60.5 fps, p50 16.65, 802,816 active |
| window-static | S1_Combined | 60.1-60.4 fps, p95 17.5, 90-97k active (strategy B) |
| throughput | see `BENCHMARK.md` section 95 | diagnostic |
| correctness | gates | 24/24 (2 SKIP), hash `0x38b05ac9dc80f813` |

## 9. Commands

```bash
# quick loop (2 repeats, 5 s, 3 models)
python tools/bench_standard.py --quick --json bench/quick.json

# full tier A (3 repeats, 10 s)
python tools/bench_standard.py --json bench/last_run.json

# compare against a baseline (exit code 1 on a hard failure)
python tools/bench_standard.py --baseline bench/baseline_rtx2060s.json

# refresh the baseline for this GPU
python tools/bench_standard.py --update-baseline bench/baseline_rtx2060s.json

# scheduling-order A/B: pin the active set so strategy-B equilibrium noise
# cannot swamp the ordering change
python tools/bench_standard.py --quick --models S1_Combined.fvm \
  --scenarios window-static --pinned-active 90000 \
  --extra-flags=--no-center-priority --json bench/ab_nocenter.json
python tools/bench_standard.py --quick --models S1_Combined.fvm \
  --scenarios window-static --pinned-active 90000 --json bench/ab_center.json
python tools/bench_standard.py --compare-only bench/ab_nocenter.json bench/ab_center.json
```
