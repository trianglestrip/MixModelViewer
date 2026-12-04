"""One-step IFC -> FVM converter for the fvmViewer pipeline.

Chains ifc2fbx (ifcopenshell tessellation -> deduped ASCII FBX) with the
repo's fbx2fvm.exe, so a BIM IFC file lands as a loadable .fvm in a single
command:

    python tools/ifc2fvm.py <input.ifc> [output.fvm] [--max-products N]

Requires Python 3.12 with the ifcopenshell wheel; fbx2fvm.exe is located
next to this repo's bin/ directory.
"""

import argparse
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
from ifc2fbx import build_fbx

REPO = Path(__file__).resolve().parent.parent
FBX2FVM = REPO / "bin" / "fbx2fvm.exe"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input")
    parser.add_argument("output", nargs="?", default=None,
                        help="defaults to <input>.fvm next to the exe output layout")
    parser.add_argument("--max-products", type=int, default=0)
    parser.add_argument("--skip", type=int, default=0)
    parser.add_argument("--threads", type=int, default=12)
    parser.add_argument("--keep-fbx", action="store_true",
                        help="keep the intermediate FBX next to the FVM")
    args = parser.parse_args()

    src = Path(args.input)
    if not src.exists():
        print(f"[ifc2fvm] input not found: {src}")
        return 1
    if args.output:
        out = Path(args.output)
    else:
        # Mirror the viewer's uicli_<name>.fvm convention: land the FVM in
        # bin/ so the HUD file list (exe dir scan) picks it up immediately.
        out = REPO / "bin" / ("ifc_" + src.stem + ".fvm")

    fbx = out.with_suffix(".fbx")
    t0 = time.time()
    geoms, models = build_fbx(src, fbx, args.max_products, args.skip, args.threads)
    t1 = time.time()
    print(f"[ifc2fvm] tessellation {t1 - t0:.1f}s -> {fbx.name} "
          f"({fbx.stat().st_size / 1e6:.1f} MB)")

    if not FBX2FVM.exists():
        print(f"[ifc2fvm] fbx2fvm.exe not found at {FBX2FVM}")
        return 1
    conv = subprocess.run(
        [str(FBX2FVM), str(fbx), str(out), f"--threads", str(args.threads)],
        capture_output=True, text=True, encoding="utf-8", errors="replace")
    sys.stdout.write(conv.stdout)
    if conv.stderr:
        sys.stderr.write(conv.stderr)
    if conv.returncode != 0:
        print(f"[ifc2fvm] fbx2fvm failed with exit code {conv.returncode}")
        return conv.returncode
    if not args.keep_fbx:
        fbx.unlink(missing_ok=True)

    print(f"[ifc2fvm] done in {time.time() - t0:.1f}s: {out} "
          f"({out.stat().st_size / 1e6:.1f} MB, {geoms} geometries, {models} instances)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
