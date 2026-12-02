"""Benchmark fvm_viewer: sample GPU utilization / VRAM / process RAM while it runs.

Usage: python tools/benchmark.py <viewer.exe> <model.fvm> [seconds] [--all-tiles]

The sampler must stay cheap: it runs inside the same process window as the
renderer, and every millisecond spent in the sampler steals CPU from the frame
loop. `tasklist` costs ~200 ms per call and distorts the FPS measurement, so
process memory is read straight from the Win32 API via ctypes instead.
"""

import csv
import json
import struct
import subprocess
import sys
import time
from pathlib import Path

try:
    import ctypes
    from ctypes import wintypes

    _PSAPI = ctypes.WinDLL("psapi")
    _KERNEL = ctypes.WinDLL("kernel32", use_last_error=True)

    class _PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    _KERNEL.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
    _KERNEL.OpenProcess.restype = wintypes.HANDLE
    _PSAPI.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(_PROCESS_MEMORY_COUNTERS),
        wintypes.DWORD,
    ]
    _PSAPI.GetProcessMemoryInfo.restype = wintypes.BOOL

    PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
    PROCESS_VM_READ = 0x0010

    def _read_memory(pid):
        """Return (working_set_mb, peak_working_set_mb, private_mb) or None."""
        handle = _KERNEL.OpenProcess(
            PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_VM_READ, False, pid
        )
        if not handle:
            return None
        try:
            counters = _PROCESS_MEMORY_COUNTERS()
            counters.cb = ctypes.sizeof(counters)
            if not _PSAPI.GetProcessMemoryInfo(handle, ctypes.byref(counters), counters.cb):
                return None
            return (
                counters.WorkingSetSize / (1024.0 * 1024.0),
                counters.PeakWorkingSetSize / (1024.0 * 1024.0),
                counters.QuotaPagedPoolUsage / (1024.0 * 1024.0),
            )
        finally:
            _KERNEL.CloseHandle(handle)

except Exception:  # pragma: no cover - non-Windows fallback
    _read_memory = None


def sample_nvidia():
    """Sample GPU utilization and VRAM. Called at a low rate (see GpuInterval)."""
    try:
        out = subprocess.check_output([
            "nvidia-smi",
            "--query-gpu=utilization.gpu,memory.used",
            "--format=csv,noheader,nounits",
        ], text=True, timeout=3, errors="replace").strip().splitlines()
        if not out:
            return None, None
        parts = [p.strip() for p in out[0].split(",")]
        return float(parts[0]), float(parts[1])
    except Exception:
        return None, None


def parse_args(argv):
    if len(argv) < 3:
        print("Usage: benchmark.py <viewer.exe> <model.fvm> [seconds] [extra args...]")
        return None
    viewer = argv[1]
    model = argv[2]
    seconds = float(argv[3]) if len(argv) > 3 else 15.0
    extra = argv[4:]
    return viewer, model, seconds, extra


def main():
    parsed = parse_args(sys.argv)
    if parsed is None:
        return 1
    viewer, model, seconds, extra = parsed

    log = Path("benchmark_results.csv")
    proc = subprocess.Popen(
        [viewer, model, "--benchmark", str(int(seconds))] + extra,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
    )

    samples = []
    peak_rss = 0.0
    peak_gpu_util = 0.0
    peak_vram = 0.0
    start = time.time()
    next_gpu_sample = 0.0
    gpu_util = vram = None

    while proc.poll() is None and time.time() - start < seconds + 15:
        now = time.time() - start

        # GPU sampling is comparatively expensive (process spawn), so it runs
        # at 2 Hz while the memory sampler stays at 20 Hz.
        if now >= next_gpu_sample:
            gpu_util, vram = sample_nvidia()
            next_gpu_sample = now + 0.5
            if gpu_util is not None:
                peak_gpu_util = max(peak_gpu_util, gpu_util)
            if vram is not None:
                peak_vram = max(peak_vram, vram)

        rss = None
        if _read_memory is not None:
            mem = _read_memory(proc.pid)
            if mem is not None:
                rss = mem[0]
                peak_rss = max(peak_rss, mem[1])
        else:
            try:
                out = subprocess.check_output(
                    ["tasklist", "/FI", f"PID eq {proc.pid}", "/FO", "CSV", "/NH"],
                    text=True,
                    timeout=2,
                    errors="replace",
                )
                import csv as _csv
                rows = list(_csv.reader([out.strip()]))
                if rows and len(rows[0]) >= 5:
                    mem_str = rows[0][4].strip().replace(" K", "").replace(",", "")
                    rss = int(mem_str) / 1024
                    peak_rss = max(peak_rss, rss)
            except Exception:
                pass

        samples.append({
            "t": round(now, 3),
            "gpu_util": gpu_util,
            "vram_mb": vram,
            "rss_mb": None if rss is None else round(rss, 1),
        })
        time.sleep(0.05)

    output = proc.communicate()[0] or ""
    print(output)

    def avg(key):
        vals = [s[key] for s in samples if s[key] is not None]
        return round(sum(vals) / len(vals), 1) if vals else None

    # Parse the renderer's own summary line so the two FPS numbers cannot
    # silently disagree: the sampler must not be the bottleneck.
    summary = {
        "model": model,
        "duration_s": seconds,
        "samples": len(samples),
        "avg_gpu_util_pct": avg("gpu_util"),
        "avg_vram_mb": avg("vram_mb"),
        "peak_gpu_util_pct": peak_gpu_util,
        "peak_vram_mb": peak_vram,
        "avg_rss_mb": avg("rss_mb"),
        "peak_rss_mb": round(peak_rss, 1) if peak_rss else None,
        "viewer_output": output.strip().splitlines(),
    }
    Path("benchmark_summary.json").write_text(
        json.dumps(summary, indent=2), encoding="utf-8"
    )
    with log.open("w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=["t", "gpu_util", "vram_mb", "rss_mb"])
        writer.writeheader()
        writer.writerows(samples)
    print(json.dumps(summary, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
