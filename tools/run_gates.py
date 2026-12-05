#!/usr/bin/env python3
"""Headless correctness gates for fvm_viewer.

Runs the viewer's built-in verification switches on the FVM assets and exits
non-zero on any failure:

  validate   cull-outputs + hide-instance consistency (synthetic models)
  pick-test  a click moves the orbit centre but never the camera
  frame-hash the rendered depth image is deterministic across two runs

Assets in assets/output are gitignored; missing ones are skipped. Run after
`cmake --build build --config Release` and converting the synthetic FBX
assets (see docs/BENCHMARK.md section 7).
"""
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
EXE = REPO / "bin" / "fvm_viewer.exe"
OUT = REPO / "assets" / "output"


def run(args):
    return subprocess.run([str(EXE), *args], capture_output=True, text=True,
                          timeout=180)


def main():
    if not EXE.exists():
        print(f"run_gates: viewer not built: {EXE}")
        return 2

    failures = 0
    checks = 0

    def report(name, ok, detail=""):
        nonlocal failures, checks
        checks += 1
        if not ok:
            failures += 1
        print(f"[gates] {name}: {'PASS' if ok else 'FAIL'}{detail}")

    # 1) Validate: cull outputs agree with the indirect commands.
    for model in ("stress_310k.fvm", "occlusion_walls_proxy.fvm",
                  "pipe_network_359k.fvm"):
        path = OUT / model
        if not path.exists():
            print(f"[gates] validate {model}: SKIP (missing asset)")
            continue
        proc = run([str(path), "--validate", "--benchmark", "6", "--all-tiles"])
        ok = proc.returncode == 0 and "FAIL" not in proc.stdout
        lines = [ln for ln in proc.stdout.splitlines() if "[validate]" in ln]
        report(f"validate {model}", ok,
               f" ({lines[0].strip() if lines else 'no validate output'})")

    # 1b) Multi-select / isolate: select-all must reproduce the baseline
    #     visible count and a one-instance selection may leave at most one.
    iso_model = OUT / "stress_310k.fvm"
    if not iso_model.exists():
        print("[gates] isolate-test: SKIP (missing asset)")
    else:
        proc = run([str(iso_model), "--isolate-test", "--benchmark", "4",
                    "--all-tiles", "--no-hud"])
        ok = proc.returncode == 0 and "[isolate-test]" in proc.stdout and \
            "PASS" in proc.stdout
        report("isolate-test stress_310k.fvm", ok)

    # 1c) SSAO: the AO factor texture must contain real occlusion.
    if not iso_model.exists():
        print("[gates] ssao-test: SKIP (missing asset)")
    else:
        proc = run([str(iso_model), "--ssao-test", "--benchmark", "4",
                    "--all-tiles", "--no-hud"])
        ok = proc.returncode == 0 and "[ssao-test]" in proc.stdout and \
            "PASS" in proc.stdout
        report("ssao-test stress_310k.fvm", ok)

    # 2) Pick: the picked click must not move eye or view direction.
    pick_model = next((OUT / m for m in ("stress_310k.fvm",
                                         "occlusion_walls_proxy.fvm",
                                         "S1_Electrical.fvm")
                       if (OUT / m).exists()), None)
    if pick_model is None:
        print("[gates] pick-test: SKIP (no asset)")
    else:
        proc = run([str(pick_model), "--pick-test", "--pick-xy", "640", "360",
                    "--benchmark", "2", "--no-hud"])
        ok = proc.returncode == 0 and "eye-drift" in proc.stdout and \
            "PASS" in proc.stdout
        report(f"pick-test {pick_model.name}", ok)

    # 3) Frame hash: the same scene renders the same depth image twice.
    hash_model = pick_model
    if hash_model is None:
        print("[gates] frame-hash: SKIP (no asset)")
    else:
        hashes = []
        for _ in range(2):
            proc = run([str(hash_model), "--all-tiles", "--benchmark", "3",
                        "--frame-hash", "--no-hud"])
            match = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            hashes.append(match.group(1) if match else None)
        ok = proc.returncode == 0 and None not in hashes and hashes[0] == hashes[1]
        report(f"frame-hash {hash_model.name}", ok, f" ({hashes[0]})")

    print(f"[gates] {checks - failures}/{checks} passed")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
