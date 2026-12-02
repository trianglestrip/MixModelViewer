"""Benchmark fvm_viewer: sample GPU utilization / VRAM / process RAM while it runs.

Usage: python tools/benchmark.py <viewer.exe> <model.fvm> [seconds]
"""

import csv
import json
import subprocess
import sys
import time
from pathlib import Path

try:
    import psutil
except ImportError:
    psutil = None


def sample_nvidia():
    try:
        out = subprocess.check_output([
            "nvidia-smi", "--query-gpu=utilization.gpu,memory.used", "--format=csv,noheader,nounits"
        ], text=True, timeout=3).strip().splitlines()
        if not out:
            return None, None
        parts = [p.strip() for p in out[0].split(",")]
        return float(parts[0]), float(parts[1])
    except Exception:
        return None, None


def main():
    if len(sys.argv) < 3:
        print("Usage: benchmark.py <viewer.exe> <model.fvm> [seconds]")
        return 1
    viewer = sys.argv[1]
    model = sys.argv[2]
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 15.0
    extra = sys.argv[4:]  # e.g. --all-tiles

    log = Path("benchmark_results.csv")
    proc = subprocess.Popen([viewer, model, "--benchmark", str(int(seconds))] + extra,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    samples = []
    start = time.time()
    while proc.poll() is None and time.time() - start < seconds + 10:
        gpu_util, vram = sample_nvidia()
        rss = None
        try:
            import subprocess as _sp
            out = _sp.check_output(["tasklist", "/FI", f"PID eq {proc.pid}", "/FO", "CSV", "/NH"],
                                   text=True, timeout=2)
            import csv as _csv
            rows = list(_csv.reader([out.strip()]))
            if rows and len(rows[0]) >= 5:
                mem_str = rows[0][4].strip().replace(" K", "").replace(",", "")
                rss = int(mem_str) / 1024
        except Exception:
            pass
        samples.append({
            "t": round(time.time() - start, 3),
            "gpu_util": gpu_util,
            "vram_mb": vram,
            "rss_mb": rss,
        })
        time.sleep(0.25)

    output = proc.communicate()[0] or ""
    print(output)

    def avg(key):
        vals = [s[key] for s in samples if s[key] is not None]
        return sum(vals) / len(vals) if vals else None

    summary = {
        "model": model,
        "duration_s": seconds,
        "samples": len(samples),
        "avg_gpu_util_pct": avg("gpu_util"),
        "avg_vram_mb": avg("vram_mb"),
        "avg_rss_mb": avg("rss_mb"),
        "viewer_output": output.strip().splitlines(),
    }
    Path("benchmark_summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")
    with log.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=["t", "gpu_util", "vram_mb", "rss_mb"])
        writer.writeheader()
        writer.writerows(samples)
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
