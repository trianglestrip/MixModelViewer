#!/usr/bin/env python3
"""Benchmark standard runner for fvm_viewer.

Implements the standard in docs/BENCHMARK_STANDARD.md:

  window-static       window + Present, default features, 10 s
  window-motion       window + Present + --motion-test, 10 s
  offscreen-throughput  --offscreen --all-tiles, 3 s (diagnostic only)

Each scenario is repeated N times (default 3); the JSON stores every repeat and
the median. `--baseline` compares the medians and applies the hard thresholds
for the windowed scenarios (fps / p95 / drawn-triangle coverage).

Usage:
  python tools/bench_standard.py --quick
  python tools/bench_standard.py --json bench/last.json
  python tools/bench_standard.py --baseline bench/baseline_rtx2060s.json
  python tools/bench_standard.py --update-baseline bench/baseline_rtx2060s.json
"""
import argparse
import hashlib
import json
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
EXE = REPO / "bin" / "fvm_viewer.exe"
OUT = REPO / "assets" / "output"

TIER_A = [
    "stress_310k.fvm",
    "occlusion_walls_proxy.fvm",
    "pipe_network_359k.fvm",
    "S1_Combined.fvm",
    "pipe_network_1m.fvm",
]
TINY = Path("build/verify/stress_tinytiles.fvm")

# Hard thresholds for the windowed scenarios (docs/BENCHMARK_STANDARD.md).
LIMITS = {
    "window-static": {"fps": 59.5, "p95": 18.5, "p99": 33.0},
    "window-motion": {"fps": 58.0, "p95": 20.0, "p99": 50.0},
}
COVERAGE_MIN_RATIO = 0.95

FPS_RE = re.compile(
    r"frames=(\d+) average=([\d.]+) ms \(([\d.]+) fps\) "
    r"p50=([\d.]+) p95=([\d.]+) p99=([\d.]+) stddev=([\d.]+)")
ACTIVE_RE = re.compile(
    r"active instances=(\d+)/(\d+) tiles=(\d+) visible\(last\)=(\d+)")
TRIS_RE = re.compile(r"tris: src=(\d+) inst=(\d+) drawn=(\d+)")
GPU_RE = re.compile(r"renderer=([^/\n]+)")


def sha256(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_viewer(model, args, timeout=300):
    proc = subprocess.run([str(EXE), str(model), *args],
                          capture_output=True, text=True, timeout=timeout)
    out = proc.stdout + proc.stderr
    return proc.returncode, out


def parse_run(out):
    rec = {}
    m = FPS_RE.search(out)
    if m:
        rec.update(frames=int(m.group(1)), avg_ms=float(m.group(2)),
                   fps=float(m.group(3)), p50=float(m.group(4)),
                   p95=float(m.group(5)), p99=float(m.group(6)),
                   stddev=float(m.group(7)))
    m = ACTIVE_RE.search(out)
    if m:
        rec.update(active=int(m.group(1)), total=int(m.group(2)),
                   tiles=int(m.group(3)), visible=int(m.group(4)))
    m = TRIS_RE.search(out)
    if m:
        rec.update(src_tris=int(m.group(1)), inst_tris=int(m.group(2)),
                   drawn=int(m.group(3)))
    m = GPU_RE.search(out)
    if m:
        rec["gpu"] = m.group(1).strip()
    rec["validate"] = ("PASS" if "[validate] cull-outputs PASS" in out and
                       "[validate] hide-instance PASS" in out else
                       "SKIP" if "[validate]" not in out else "FAIL")
    return rec


def scenario_args(name, quick, pinned_active=0):
    pin = (["--hard-max-active", "--max-active", str(pinned_active)]
           if pinned_active > 0 else [])
    if name == "window-static":
        return ["--benchmark", "5" if quick else "10", "--no-hud", *pin]
    if name == "window-motion":
        return ["--benchmark", "5" if quick else "10", "--no-hud",
                "--motion-test", *pin]
    if name == "offscreen-throughput":
        return ["--benchmark", "3", "--no-hud", "--offscreen", "--all-tiles"]
    raise ValueError(name)


def median_repeat(repeats, key):
    vals = [r[key] for r in repeats if key in r]
    return statistics.median(vals) if vals else None


def summarize(repeats):
    out = {}
    for key in ("fps", "p50", "p95", "p99", "stddev", "active", "drawn",
                "frames", "tiles"):
        val = median_repeat(repeats, key)
        if val is not None:
            out[key] = val
    out["repeats"] = repeats
    return out


def run_model(model, scenarios, repeats, extra, quick, pinned_active=0):
    entry = {"path": str(model), "bytes": model.stat().st_size,
             "sha256": sha256(model), "scenarios": {}}
    for name in scenarios:
        recs = []
        for i in range(repeats):
            code, out = run_viewer(model, [*scenario_args(name, quick, pinned_active), *extra])
            if code != 0:
                print(f"[bench] {model.name} {name}: rc={code}")
            rec = parse_run(out)
            if name == "window-static" and i == 0:
                # Correctness is part of the standard; run it once per model
                # with the full reference view (all tiles).
                vcode, vout = run_viewer(model, ["--validate", "--all-tiles",
                                                 "--benchmark", "1", "--no-hud"])
                rec["validate"] = parse_run(vout).get("validate", "FAIL")
                if rec["validate"] == "FAIL":
                    print(f"[bench] {model.name}: VALIDATE FAIL")
            recs.append(rec)
            print(f"[bench] {model.name} {name} #{i + 1}: "
                  f"fps={rec.get('fps', '?')} p95={rec.get('p95', '?')} "
                  f"active={rec.get('active', '?')} drawn={rec.get('drawn', '?')}")
        entry["scenarios"][name] = summarize(recs)
    return entry


def compare(baseline, current, pinned=False):
    failures = []
    print("\n[bench] comparison vs baseline (medians)")
    print(f"{'model':<24}{'scenario':<20}{'fps':>7}{'dFps':>7}"
          f"{'p95':>7}{'active':>9}{'drawn':>12}{'dDraw':>8}  verdict")
    for model_name, mbase in baseline.get("models", {}).items():
        mcur = current["models"].get(model_name)
        if not mcur:
            continue
        for scen, base in mbase.get("scenarios", {}).items():
            cur = mcur.get("scenarios", {}).get(scen)
            if not cur:
                continue
            verdict = "ok"
            if scen in LIMITS:
                lim = LIMITS[scen]
                if cur.get("fps", 0) < lim["fps"]:
                    verdict = f"FAIL fps<{lim['fps']}"
                elif cur.get("p95", 1e9) > lim["p95"]:
                    verdict = f"FAIL p95>{lim['p95']}"
                elif cur.get("p99", 1e9) > lim["p99"]:
                    verdict = f"FAIL p99>{lim['p99']}"
                elif pinned and scen == "window-static" and base.get("drawn") and \
                        cur.get("drawn", 0) < base["drawn"] * COVERAGE_MIN_RATIO:
                    # Strategy-B models equilibrate anywhere between ~40% and
                    # ~80% of the model between runs, so coverage is only
                    # comparable with a pinned active set (docs/BENCHMARK_STANDARD.md).
                    verdict = "FAIL drawn coverage"
            if verdict != "ok":
                failures.append(f"{model_name} {scen}: {verdict}")
            base_fps = base.get("fps") or 0.0
            cur_fps = cur.get("fps") or 0.0
            base_drawn = base.get("drawn") or 0
            cur_drawn = cur.get("drawn") or 0
            dd = (100.0 * (cur_drawn - base_drawn) / base_drawn) if base_drawn else 0.0
            print(f"{model_name:<24}{scen:<20}"
                  f"{cur_fps:>7.1f}{cur_fps - base_fps:>+7.1f}"
                  f"{cur.get('p95', 0):>7.2f}{cur.get('active', 0):>9.0f}"
                  f"{cur_drawn:>12.0f}{dd:>+7.1f}%  {verdict}")
    return failures


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--quick", action="store_true",
                    help="5 s windowed, 2 repeats, 3 models")
    ap.add_argument("--repeats", type=int, default=None)
    ap.add_argument("--models", nargs="*", default=None)
    ap.add_argument("--scenarios", nargs="*", default=None)
    ap.add_argument("--extra-flags", nargs="*", default=[])
    ap.add_argument("--json", default="bench/last_run.json")
    ap.add_argument("--baseline", default=None)
    ap.add_argument("--update-baseline", default=None)
    ap.add_argument("--pinned-active", type=int, default=0,
                    help="pin --hard-max-active --max-active N (scheduling-order A/B)")
    ap.add_argument("--compare-only", nargs=2, metavar=("BASELINE", "CURRENT"),
                    default=None, help="compare two JSON files, do not run")
    args = ap.parse_args()

    if args.compare_only:
        b = json.loads((REPO / args.compare_only[0]).read_text(encoding="utf-8"))
        c = json.loads((REPO / args.compare_only[1]).read_text(encoding="utf-8"))
        failures = compare(b, c, True)
        print("\n[bench] PASS" if not failures else "\n[bench] FAIL")
        return 1 if failures else 0

    if not EXE.exists():
        print(f"viewer not built: {EXE}")
        return 2

    repeats = args.repeats or (2 if args.quick else 3)
    scenarios = args.scenarios or ["window-static", "window-motion",
                                   "offscreen-throughput"]
    names = args.models or (["stress_310k.fvm", "pipe_network_1m.fvm",
                             "S1_Combined.fvm"] if args.quick else TIER_A)

    models = []
    for name in names:
        p = (OUT / name) if (OUT / name).exists() else (REPO / name)
        if p.exists():
            models.append(p)
        else:
            print(f"[bench] skip missing {name}")
    if not models:
        print("[bench] no models")
        return 2

    result = {"schema": 1, "generated": time.strftime("%Y-%m-%dT%H:%M:%S"),
              "exe": str(EXE), "repeats": repeats,
              "extra_flags": args.extra_flags, "models": {}}
    for model in models:
        print(f"[bench] model {model.name}")
        result["models"][model.name] = run_model(
            model, scenarios, repeats, args.extra_flags, args.quick,
            args.pinned_active)

    out_path = REPO / args.json
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(f"\n[bench] wrote {out_path}")

    failures = []
    baseline_path = args.baseline or args.update_baseline
    if baseline_path:
        bp = REPO / baseline_path
        if bp.exists():
            baseline = json.loads(bp.read_text(encoding="utf-8"))
            failures = compare(baseline, result, args.pinned_active > 0)
        else:
            print(f"[bench] baseline not found: {bp}")
    if args.update_baseline:
        bp = REPO / args.update_baseline
        bp.parent.mkdir(parents=True, exist_ok=True)
        bp.write_text(json.dumps(result, indent=2), encoding="utf-8")
        print(f"[bench] baseline updated: {bp}")

    if failures:
        print("\n[bench] FAIL")
        for f in failures:
            print("  -", f)
        return 1
    print("\n[bench] PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
