#!/usr/bin/env python3
"""Negative tests for the FVM reader's section-directory bounds checks.

Constructs malformed FVM headers whose uint64 offset+size additions wrap
around, so a naive `offset + size > fileSize` check passes and maps memory
outside the file. Every case must be rejected by Model::open() with the
"section out of bounds" error and a non-zero viewer exit code.

Run after building the viewer:
    python tools/fvm_bounds_test.py
"""
import re
import struct
import subprocess
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
EXE = REPO / "bin" / "fvm_viewer.exe"
SRC = REPO / "assets" / "output" / "S1_Structure.fvm"

U64 = (1 << 64) - 1


def build_cases(raw: bytes):
    """Return (name, bytes) for each malformed variant."""
    dir_off = struct.unpack_from("<Q", raw, 48)[0]
    section_count = struct.unpack_from("<I", raw, 8)[0]
    out = []

    # Case 1: an optional section (kind 12) whose offset+size wraps.
    # offset = U64-100, size = 200 -> sum wraps to 100 (< file size).
    b = bytearray(raw)
    entry = dir_off + 11 * 32  # last entry in S1_Structure (occlusionProxy)
    struct.pack_into("<QQ", b, entry + 8, U64 - 100, 200)
    out.append(("section-offset-wrap", bytes(b)))

    # Case 2: the section directory itself: dirOffset + count*32 wraps.
    # dirOffset = U64-32, count unchanged -> end wraps to a small number.
    b = bytearray(raw)
    struct.pack_into("<Q", b, 48, U64 - 32)
    out.append(("directory-offset-wrap", bytes(b)))

    # Case 3: a mandatory section (instances, kind 5) wraps. The reader must
    # reject before reinterpret_cast; otherwise base+offset is a wild pointer.
    b = bytearray(raw)
    entry = dir_off + 4 * 32
    struct.pack_into("<QQ", b, entry + 8, U64 - 100, 200)
    out.append(("instances-offset-wrap", bytes(b)))

    return out


def main():
    missing = [str(p) for p in (EXE, SRC) if not p.exists()]
    if missing:
        print(f"fvm_bounds_test: missing {', '.join(missing)}")
        return 2

    raw = SRC.read_bytes()
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        for name, payload in build_cases(raw):
            path = Path(tmp) / f"{name}.fvm"
            path.write_bytes(payload)
            proc = subprocess.run(
                [str(EXE), str(path), "--benchmark", "1", "--no-hud", "--offscreen"],
                capture_output=True, timeout=60,
            )
            # Viewer prints some paths in the local GBK code page.
            err = (proc.stderr or b"").decode("utf-8", "replace") + \
                  (proc.stdout or b"").decode("utf-8", "replace")
            rejected = "section out of bounds" in err or "section directory out of bounds" in err
            ok = proc.returncode != 0 and rejected
            print(f"[fvm-bounds] {name}: {'PASS' if ok else 'FAIL'} "
                  f"(rc={proc.returncode}, "
                  f"{'rejected' if rejected else 'ACCEPTED or wrong error'})")
            if not ok:
                failures += 1
                snippet = err.strip().splitlines()
                print("    " + (snippet[-1] if snippet else "(no output)"))

    print(f"[fvm-bounds] {len(build_cases(raw)) - failures}/{len(build_cases(raw))} passed")
    return 0 if failures == 0 else 1


if __name__ == "__main__":
    raise SystemExit(main())
