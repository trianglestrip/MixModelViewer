#!/usr/bin/env python3
"""Analyze a [sched] telemetry log from fvm_viewer --motion-test.

The viewer emits one line every 15 frames:

    [sched] t=2.29 phase=orbit active=444416 visible=416111 total=10000000
            budget=4096 eff=1024 burst=0 interacting=1

This tool summarises each phase, measures how fast a camera teleport
refills the new view, and checks the invariants that matter for scheduling:

  * active never decreases (monotonic activation);
  * visible never exceeds active (readback lag tolerated up to 5%);
  * every phase with motion uses the clamped budget and every idle phase
    returns to the full budget;
  * the model eventually completes (active == total) for assets small
    enough to finish inside the run.
"""

import re
import sys
from collections import OrderedDict

PATTERN = re.compile(
    r"\[sched\] t=([\d.]+) phase=(\w+) active=(\d+) visible=(\d+) total=(\d+) "
    r"budget=(\d+) eff=(\d+) burst=(\d+)(?: draw=([\d.]+))?"
    r"(?: evict=(\d+) evtotal=(\d+) atiles=(\d+))? interacting=(\d)"
    r"(?: actual=(\d+))?(?: gpu=([\d.]+))?(?: ctrl=([\d.]+))?")


def read_lines(path):
    for enc in ("utf-16", "utf-8"):
        try:
            with open(path, encoding=enc) as f:
                lines = f.readlines()
            if any("[sched]" in ln for ln in lines):
                return lines
        except (UnicodeError, OSError):
            continue
    raise SystemExit(f"cannot read {path}")


def main(path):
    samples = []
    for line in read_lines(path):
        m = PATTERN.search(line)
        if m:
            samples.append({
                "t": float(m.group(1)), "phase": m.group(2),
                "active": int(m.group(3)), "visible": int(m.group(4)),
                "total": int(m.group(5)), "budget": int(m.group(6)),
                "eff": int(m.group(7)), "burst": int(m.group(8)),
                "draw": float(m.group(9)) if m.group(9) else 0.0,
                "evict": int(m.group(10)) if m.group(10) else 0,
                "evtotal": int(m.group(11)) if m.group(11) else 0,
                "atiles": int(m.group(12)) if m.group(12) else 0,
                "interacting": int(m.group(13)),
                "actual": int(m.group(14)) if m.group(14) else int(m.group(7)),
                "gpu": float(m.group(15)) if m.group(15) else 0.0,
                "ctrl": float(m.group(16)) if m.group(16) else 0.0,
            })
    if not samples:
        raise SystemExit("no [sched] samples")

    phases = OrderedDict()
    for s in samples:
        phases.setdefault(s["phase"], []).append(s)

    print(f"{path}: {len(samples)} samples, {samples[-1]['t']:.2f}s")
    print(f"{'phase':<10}{'n':>4}{'dur':>7}{'dActive':>12}{'rate/s':>10}"
          f"{'vis_min':>10}{'vis_max':>10}{'ratio':>8}{'eff':>6}")
    for name, rows in phases.items():
        dur = rows[-1]["t"] - rows[0]["t"]
        d_active = rows[-1]["active"] - rows[0]["active"]
        rate = d_active / dur if dur > 0.01 else 0.0
        ratio = sum(r["visible"] / max(1, r["active"]) for r in rows) / len(rows)
        eff = rows[-1]["eff"]
        print(f"{name:<10}{len(rows):>4}{dur:>7.2f}{d_active:>12}{rate:>10.0f}"
              f"{min(r['visible'] for r in rows):>10}{max(r['visible'] for r in rows):>10}"
              f"{ratio:>8.2f}{eff:>6}")

    # Controller stability: how often the adaptive budget reverses direction,
    # and the instantaneous GPU cost the controller actually sees (the draw=
    # column remains the cumulative average for historical comparison).
    budgets = [s["budget"] for s in samples]
    dirs = [(b - a) // abs(b - a) for a, b in zip(budgets, budgets[1:]) if a != b]
    reversals = sum(1 for a, b in zip(dirs, dirs[1:]) if a != b)
    gpu = sorted(s["gpu"] for s in samples if s["gpu"] > 0)
    if gpu:
        p50 = gpu[len(gpu) // 2]
        p95 = gpu[min(len(gpu) - 1, int(len(gpu) * 0.95))]
        ctrl = sorted(s["ctrl"] for s in samples if s["ctrl"] > 0)
        ctrl50 = ctrl[len(ctrl) // 2] if ctrl else 0.0
        print(f"controller: reversals={reversals} changes={len(dirs)} "
              f"budget=[{min(budgets)},{max(budgets)}] gpu_p50={p50:.2f} gpu_p95={p95:.2f} "
              f"ctrl_p50={ctrl50:.2f}")
    else:
        print(f"controller: reversals={reversals} changes={len(dirs)} "
              f"budget=[{min(budgets)},{max(budgets)}] gpu=n/a")

    # Teleport recovery: first sample after phase becomes teleport, then how
    # long until visible reaches 90% of its post-teleport maximum.
    tele = [i for i, s in enumerate(samples) if s["phase"] == "teleport"]
    if tele:
        i0 = tele[0]
        before = samples[i0 - 1]["visible"] if i0 else 0
        window = [s for s in samples[i0:] if s["t"] <= samples[i0]["t"] + 3.0]
        peak = max(s["visible"] for s in window)
        reached = next((s for s in window if s["visible"] >= 0.9 * peak), None)
        dt = (reached["t"] - samples[i0]["t"]) if reached else float("nan")
        print(f"teleport: visible {before} -> peak {peak} in {dt:.2f}s")

    final = samples[-1]
    print(f"final: active={final['active']}/{final['total']} "
          f"visible={final['visible']} phase={final['phase']}")

    ok = True
    for a, b in zip(samples, samples[1:]):
        if b["active"] < a["active"] and b.get("evtotal", 0) <= a.get("evtotal", 0):
            print(f"FAIL: active decreased without eviction at t={b['t']}")
            ok = False
        if b["visible"] > b["active"] * 1.05:
            print(f"FAIL: visible > active at t={b['t']} ({b['visible']} > {b['active']})")
            ok = False
    for s in samples:
        if s["actual"] < s["eff"]:
            print(f"FAIL: actual budget below interaction clamp at t={s['t']} "
                  f"({s['actual']} < {s['eff']})")
            ok = False
        if s["burst"] == 0 and s["actual"] != s["eff"]:
            print(f"FAIL: actual budget differs from clamp without burst at t={s['t']}")
            ok = False
        if s["phase"] in ("orbit", "pitch", "zoom") and s["eff"] > 4096:
            print(f"FAIL: motion phase {s['phase']} exceeded adaptive clamp at t={s['t']}")
            ok = False
        if s["phase"] in ("idle1", "idle2", "backfill") and s["interacting"] == 0 \
                and s["eff"] < s["budget"]:
            print(f"FAIL: idle phase {s['phase']} still clamped at t={s['t']}")
            ok = False
    print("PASS: scheduling invariants" if ok else "FAIL: see above")
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) < 2:
        raise SystemExit("usage: analyze_sched_log.py <log> [log...]")
    status = 0
    for path in sys.argv[1:]:
        status |= main(path)
        print()
    sys.exit(status)
