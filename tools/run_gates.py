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
    # --offscreen: pbuffer context instead of a window. The gates need no
    # input, and the depth hash is identical to the windowed path, so the
    # whole gate suite runs without popping a window (CI / background runs).
    return subprocess.run([str(EXE), *args, "--offscreen"],
                          capture_output=True, text=True, timeout=180)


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

    def color_gate(model, baseline, label):
        """Render `model` offscreen and require its color hash == baseline."""
        if not model.exists() or not baseline:
            print(f"[gates] {label}: SKIP (missing asset)")
            return
        proc = run([str(model), "--benchmark", "1", "--no-hud", "--frame-hash"])
        match = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
        got = match.group(1) if match else None
        report(label, proc.returncode == 0 and got is not None and got == baseline,
               f" ({got or '?'} vs {baseline})")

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

    # 1a) Environment IBL must not change culling counts: the sky background
    #     writes no depth, and the IBL only changes shading.
    env_path = OUT / "stress_310k.fvm"
    if env_path.exists():
        proc = run([str(env_path), "--validate", "--benchmark", "3",
                    "--all-tiles", "--env", "studio"])
        ok = proc.returncode == 0 and "FAIL" not in proc.stdout
        lines = [ln for ln in proc.stdout.splitlines() if "[validate]" in ln]
        report("validate env studio stress_310k.fvm", ok,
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

    # 2c) Cost-cap rotation probe: pin the active-cost cap at a quarter of the
    #     model cost, run the scripted motion, and require the reclaim pass to
    #     keep the visible region streaming without a stuck run. Calibrated
    #     2026-12-12: five runs (visible eviction on and off) all reported 0
    #     stuck frames, so the gate threshold is 10. The 77.5k-tile asset lives
    #     in build/verify; SKIP when it has not been generated.
    tiny = REPO / "build" / "verify" / "stress_tinytiles.fvm"
    if not tiny.exists():
        print("[gates] cap-rotate-test: SKIP (missing asset)")
    else:
        proc = run([str(tiny), "--cap-rotate-test", "--motion-test",
                    "--benchmark", "8", "--no-hud"])
        out = proc.stdout + proc.stderr
        match = re.search(r"stuckFramesMax=(\d+) (PASS|FAIL)", out)
        ok = proc.returncode == 0 and match is not None and \
            match.group(2) == "PASS" and int(match.group(1)) < 10
        report("cap-rotate-test stress_tinytiles.fvm", ok,
               f" (stuckFramesMax={match.group(1) if match else '?'})")

    # 2) Pick: the picked click must not move eye or view direction.
    pick_model = next((OUT / m for m in ("stress_310k.fvm",
                                         "occlusion_walls_proxy.fvm")
                       if (OUT / m).exists()), None)
    if pick_model is None:
        print("[gates] pick-test: SKIP (no asset)")
    else:
        proc = run([str(pick_model), "--pick-test", "--pick-xy", "640", "360",
                    "--benchmark", "2", "--no-hud"])
        hit = re.search(r"\[pick-test\] x=\d+ y=\d+ encoded=(\d+)", proc.stdout)
        verdict = re.search(r"\[pick-test\] (hit|miss)[^\n]*eye-drift", proc.stdout)
        encoded = int(hit.group(1)) if hit else 0
        ok = proc.returncode == 0 and encoded != 0 and \
            verdict is not None and verdict.group(1) == "hit" and \
            "PASS" in proc.stdout
        report(f"pick-test {pick_model.name}", ok,
               f" (encoded={encoded}, {verdict.group(1) if verdict else 'no verdict'})")

    # 2b) Geometry slab LRU under a tight VRAM budget: the auto-slab must cap
    #     slots below the chunk count (real eviction pressure) and still pass
    #     the residency test. ferrari_split_tiny.fvm is generated with
    #     `fbx2fvm ferrari.fbx ... --split-tris 50000 --tile-size 8`.
    slab_model = OUT / "fixtures" / "ferrari_split_tiny.fvm"
    if not slab_model.exists():
        print("[gates] geom-slab-lru: SKIP (missing asset)")
    else:
        proc = run([str(slab_model), "--benchmark", "2", "--no-hud",
                    "--vram-budget-mb", "12", "--geom-slab-chunk-geoms", "1",
                    "--geom-residency-test"])
        # [geom-slab] goes to stderr, the test verdict to stdout.
        out = proc.stdout + proc.stderr
        match = re.search(r"\[geom-slab\] chunks=(\d+) slots=(\d+)", out)
        capped = match is not None and int(match.group(2)) < int(match.group(1))
        ok = proc.returncode == 0 and "[geom-residency-test] PASS" in out and capped
        report("geom-slab-lru ferrari_split_tiny.fvm", ok,
               f" (chunks={match.group(1) if match else '?'} "
               f"slots={match.group(2) if match else '?'})")

    # 2c) Textured triangle: the texture pipeline fixture (UV + material +
    #     embedded 2x2 RGBA texture) must actually draw geometry. Generated by
    #     a standalone writer test; SKIP when the fixture is absent.
    tex_model = OUT / "fixtures" / "textured_triangle.fvm"
    if not tex_model.exists():
        print("[gates] textured-triangle: SKIP (missing asset)")
    else:
        # --frame-hash also prints the color hash used by the zlib comparison.
        proc = run([str(tex_model), "--benchmark", "1", "--no-hud", "--frame-hash"])
        match = re.search(r"drawn=(\d+)", proc.stdout)
        chash = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
        ok = proc.returncode == 0 and match is not None and int(match.group(1)) > 0
        report("textured-triangle textured_triangle.fvm", ok,
               f" (drawn={match.group(1) if match else '?'})")
        # Same texture stored zlib-compressed (format=1) / BC1 (format=2):
        # both must decode to the identical image, so the color hash must match.
        baseline = chash.group(1) if chash else None
        color_gate(OUT / "fixtures" / "textured_triangle_zlib.fvm", baseline,
                   "textured-triangle-zlib textured_triangle_zlib.fvm")
        color_gate(OUT / "fixtures" / "textured_triangle_bc1.fvm", baseline,
                   "textured-triangle-bc1 textured_triangle_bc1.fvm")
        # BC7/BPTC compressed texture (format=3). BC7 encoding is LOSSY, so
        # the color hash legitimately differs from the RGBA8 baseline; the
        # gate requires the texture path active and geometry drawn.
        bc7_model = OUT / "fixtures" / "textured_triangle_bc7.fvm"
        if bc7_model.exists():
            proc4 = run([str(bc7_model), "--benchmark", "1", "--no-hud", "--frame-hash"])
            drawn4 = re.search(r"drawn=(\d+)", proc4.stdout)
            active4 = re.search(r"\[tex\].*active=(\d)", proc4.stdout)
            ok4 = (proc4.returncode == 0 and drawn4 is not None and int(drawn4.group(1)) > 0
                   and active4 is not None and active4.group(1) == "1")
            report("textured-triangle-bc7 textured_triangle_bc7.fvm", ok4,
                   f" (drawn={drawn4.group(1) if drawn4 else '?'}, "
                   f"active={active4.group(1) if active4 else '?'}; BC7 is lossy)")
        else:
            print("[gates] textured-triangle-bc7: SKIP (missing asset)")
        # Mixed-format arrays: one RGBA8 texture + one BC1 texture must render
        # the same image as the all-RGBA8 reference (two pools, two samplers).
        mixed = OUT / "fixtures" / "textured_mixed.fvm"
        mixed_ref = OUT / "fixtures" / "textured_mixed_ref.fvm"
        if mixed.exists() and mixed_ref.exists():
            proc5 = run([str(mixed_ref), "--benchmark", "1", "--no-hud", "--frame-hash"])
            match5 = re.search(r"color-hash=(0x[0-9a-f]+)", proc5.stdout)
            color_gate(mixed, match5.group(1) if match5 else None,
                       "textured-mixed-arrays")
        else:
            print("[gates] textured-mixed-arrays: SKIP (missing asset)")

    # 2e) Textured conversion (WIC): generate a textured cube FBX twice (PNG as
    #     an external file and embedded as base64), convert both, and require
    #     the texture path active with identical color hashes. A third build
    #     with zlib compression disabled must render the same colors (the
    #     compression is lossless).
    conv_exe = REPO / "bin" / "fbx2fvm.exe"
    gen = REPO / "tools" / "gen_textured_fbx.py"
    tmp = REPO / "build" / "verify" / "gate_textured"
    if not conv_exe.exists() or not gen.exists():
        print("[gates] textured-convert: SKIP (missing executable/generator)")
    else:
        tmp.mkdir(parents=True, exist_ok=True)
        hashes = []
        depths = []
        ok = True
        # 64x64: large enough that zlib actually shrinks the payload.
        # bc1: the converter-side BC1 encoder. The checker's colors are solid
        # within 4x4 blocks, so BC1 is exact here and must match too.
        for gen_extra, conv_extra, name in (
                (["--size", "64"], [], "ext"),
                (["--size", "64", "--embed"], [], "emb"),
                (["--size", "64"], ["--no-texture-compress"], "raw"),
                (["--size", "64"], ["--texture-bc1"], "bc1")):
            fbx = tmp / f"textured_{name}.fbx"
            fvm = tmp / f"textured_{name}.fvm"
            subprocess.run([sys.executable, str(gen), str(fbx), *gen_extra],
                           capture_output=True, text=True, timeout=120)
            conv = subprocess.run([str(conv_exe), str(fbx), str(fvm), *conv_extra],
                                  capture_output=True, text=True, timeout=120)
            if conv.returncode != 0 or not fvm.exists():
                ok = False
                break
            proc = run([str(fvm), "--benchmark", "1", "--no-hud", "--frame-hash"])
            match = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            depth = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            tex = re.search(r"\[tex\].*active=(\d)", proc.stdout)
            hashes.append(match.group(1) if match else None)
            depths.append(depth.group(1) if depth else None)
            ok = ok and proc.returncode == 0 and match is not None and \
                tex is not None and tex.group(1) == "1"
        report("textured-convert (WIC)", ok and len(hashes) == 4 and
               hashes[0] is not None and hashes[0] == hashes[1] == hashes[2] == hashes[3],
               f" (ext/emb/raw/bc1 {hashes})")

        # 2e-1b) BC7 mode 6: the converter's BC7 encoder is lossy on channels
        #        with mixed parity (one P-bit per endpoint covers RGBA), so the
        #        color hash is recorded instead of compared with RGBA8. The
        #        depth hash must match the RGBA8 build (same geometry path) and
        #        the compressed pool must be the one in use. A color-hash change
        #        means the encoder or the driver's BC7 decode changed.
        bc7_fvm = tmp / "textured_bc7.fvm"
        conv = subprocess.run([str(conv_exe), str(tmp / "textured_ext.fbx"),
                               str(bc7_fvm), "--texture-bc7"],
                              capture_output=True, text=True, timeout=120)
        bc7_ok = conv.returncode == 0 and bc7_fvm.exists()
        bc7_color = bc7_depth = None
        if bc7_ok:
            proc = run([str(bc7_fvm), "--benchmark", "1", "--no-hud", "--no-ssao", "--frame-hash"])
            cm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            dm = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            pool = re.search(r"\[tex\].*layers=\[0/0,1/1\]", proc.stdout)
            bc7_color = cm.group(1) if cm else None
            bc7_depth = dm.group(1) if dm else None
            bc7_ok = proc.returncode == 0 and pool is not None and \
                bc7_depth == depths[0] and bc7_color == "0x6d46fe4b460d7fa2"
        report("textured-convert (BC7 mode 6)", bc7_ok,
               f" (depth {bc7_depth} color {bc7_color})")

        # 2e-2b) Adaptive render scale (--render-scale auto):
        #   - a fast model must stay at native scale (do not trade quality
        #     when the frame target is met);
        #   - an overdraw-bound fixture (translucent cube x 20000) must
        #     converge downward.
        fast = OUT / "occlusion_walls_proxy.fvm"
        if fast.exists():
            proc = run([str(fast), "--benchmark", "3", "--no-hud",
                        "--motion-test", "--render-scale", "auto"])
            out = proc.stdout + proc.stderr
            changes = re.findall(r"\[render-scale\] ([\d.]+) -> ([\d.]+)", out)
            report("adaptive render-scale (fast model stays native)",
                   proc.returncode == 0 and len(changes) == 0,
                   f" ({len(changes)} changes)")
        else:
            print("[gates] adaptive render-scale (fast): SKIP (missing asset)")

        overdraw_dir = REPO / "build" / "verify" / "gate_scale"
        overdraw_dir.mkdir(parents=True, exist_ok=True)
        od_fbx = overdraw_dir / "overdraw.fbx"
        od_fvm = overdraw_dir / "overdraw.fvm"
        subprocess.run([sys.executable, str(gen), str(od_fbx),
                        "--size", "16", "--alpha", "0.5"],
                       capture_output=True, text=True, timeout=120)
        subprocess.run([str(conv_exe), str(od_fbx), str(od_fvm),
                        "--instances", "20000"],
                       capture_output=True, text=True, timeout=120)
        if od_fvm.exists():
            proc = run([str(od_fvm), "--benchmark", "3", "--no-hud",
                        "--motion-test", "--render-scale", "auto"])
            out = proc.stdout + proc.stderr
            changes = re.findall(r"\[render-scale\] ([\d.]+) -> ([\d.]+)", out)
            final = float(changes[-1][1]) if changes else 1.0
            report("adaptive render-scale (overdraw converges)",
                   proc.returncode == 0 and len(changes) > 0 and final <= 0.5,
                   f" ({len(changes)} changes, final {final:.2f})")
        else:
            print("[gates] adaptive render-scale (overdraw): SKIP (conversion failed)")

        # 2e-1c) Normal map: the same cube with a normal map must shade
        #        differently (material.normalTextureId is sampled and perturbs
        #        the shading normal) while the depth image stays equal.
        nrm_fbx = tmp / "textured_nrm.fbx"
        nrm_fvm = tmp / "textured_nrm.fvm"
        subprocess.run([sys.executable, str(gen), str(nrm_fbx),
                        "--size", "64", "--normal"],
                       capture_output=True, text=True, timeout=120)
        conv = subprocess.run([str(conv_exe), str(nrm_fbx), str(nrm_fvm)],
                              capture_output=True, text=True, timeout=120)
        nrm_ok = False
        nrm_color = nrm_depth = None
        if conv.returncode == 0 and nrm_fvm.exists():
            proc = run([str(nrm_fvm), "--benchmark", "1", "--no-hud", "--frame-hash"])
            cm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            dm = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            tex = re.search(r"\[tex\].*textureEntries=(\d+)", proc.stdout)
            nrm_color = cm.group(1) if cm else None
            nrm_depth = dm.group(1) if dm else None
            base = hashes[0] if hashes else None
            nrm_ok = proc.returncode == 0 and nrm_color is not None and \
                nrm_color != base and nrm_depth == depths[0] and \
                tex is not None and tex.group(1) == "3"
        report("textured-normal-map", nrm_ok,
               f" (color {nrm_color} vs base {hashes[0] if hashes else None}, depth {nrm_depth})")

        # 2e-1d) Environment IBL: a preset changes the shaded color while the
        #        sky background writes no depth (the depth hash must match the
        #        no-environment baseline), and two presets must differ.
        env_fvm = tmp / "textured_raw.fvm"
        env_ok = False
        env_colors = []
        none_color = None
        if ok and env_fvm.exists() and depths and depths[0] is not None:
            # Explicit no-environment baseline (studio is the default now).
            proc = run([str(env_fvm), "--benchmark", "1", "--no-hud",
                        "--frame-hash", "--env", "none"])
            nm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            nd = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            none_color = nm.group(1) if nm else None
            none_ok = proc.returncode == 0 and none_color is not None and \
                nd is not None and nd.group(1) == depths[0]
            for preset in ("studio", "sunset"):
                proc = run([str(env_fvm), "--benchmark", "1", "--no-hud",
                            "--frame-hash", "--env", preset])
                cm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
                dm = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
                if proc.returncode != 0 or cm is None or dm is None or \
                        dm.group(1) != depths[0]:
                    env_colors.append(None)
                else:
                    env_colors.append(cm.group(1))
            env_ok = none_ok and None not in env_colors and \
                env_colors[0] != none_color and env_colors[1] != none_color and \
                env_colors[0] != env_colors[1]
        report("env-ibl (studio/sunset)", env_ok,
               f" (colors {env_colors[0] if env_colors else None} / "
               f"{env_colors[1] if len(env_colors) > 1 else None} vs none {none_color}, "
               f"depth {depths[0] if depths else None})")

        # Default (no --env) must load the studio environment.
        default_ok = False
        default_color = None
        if env_ok:
            proc = run([str(env_fvm), "--benchmark", "1", "--no-hud", "--frame-hash"])
            dm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            dd = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            default_color = dm.group(1) if dm else None
            default_ok = proc.returncode == 0 and default_color == env_colors[0] and \
                dd is not None and dd.group(1) == depths[0]
        report("env-default (studio)", default_ok,
               f" (color {default_color}, studio {env_colors[0] if env_colors else None})")

        # The sky background must contribute to the image: toggling it off
        # changes the color hash while the depth hash stays the same.
        bg_ok = False
        bg_color = bg_depth = None
        if env_ok:
            proc = run([str(env_fvm), "--benchmark", "1", "--no-hud",
                        "--frame-hash", "--env", "studio", "--no-env-bg"])
            bm = re.search(r"color-hash=(0x[0-9a-f]+)", proc.stdout)
            bd = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            bg_color = bm.group(1) if bm else None
            bg_depth = bd.group(1) if bd else None
            bg_ok = proc.returncode == 0 and bg_color is not None and \
                bg_color != env_colors[0] and bg_depth == depths[0]
        report("env-background (sky vs solid)", bg_ok,
               f" (color {bg_color} vs sky {env_colors[0] if env_colors else None}, "
               f"depth {bg_depth})")

        # 2e-2) Exact box selection: the rectangle pick must agree with the
        #       point pick on a single pixel. Uses the textured cube (convex,
        #       no shared edges) generated above.
        if ok and (tmp / "textured_ext.fvm").exists():
            proc = run([str(tmp / "textured_ext.fvm"), "--box-select-test",
                        "640", "360", "640", "360", "--benchmark", "1",
                        "--all-tiles", "--no-hud"])
            match = re.search(r"\[box-select-test\][^\n]*", proc.stdout)
            line = match.group(0) if match else "no output"
            report("box-select textured cube", proc.returncode == 0 and "PASS" in line,
                   f" ({line})")
        else:
            print("[gates] box-select textured cube: SKIP (no textured asset)")

    # 2d) TAA: with a fixed frame count the depth image must be deterministic
    #     across runs. (The TAA color history depends on async upload timing,
    #     so only depth is compared; it differs from the non-TAA path by
    #     design because TAA renders through MRT/offscreen targets.)
    if iso_model.exists():
        hashes = []
        for _ in range(2):
            proc = run([str(iso_model), "--taa", "--all-tiles",
                        "--benchmark-frames", "32", "--frame-hash", "--no-hud"])
            match = re.search(r"depth-hash=(0x[0-9a-f]+)", proc.stdout)
            hashes.append(match.group(1) if match else None)
        ok = proc.returncode == 0 and None not in hashes and hashes[0] == hashes[1]
        report("taa-fixed-frames stress_310k.fvm", ok, f" ({hashes[0]})")
        # Color history determinism on the small fixture: with a single instance
        # chunk there is no async-upload timing to perturb the history, so the
        # TAA COLOR hash must reproduce exactly (on large assets upload timing
        # still makes it vary, which is why only depth is gated there).
        taa_model = OUT / "fixtures" / "textured_triangle.fvm"
        if taa_model.exists():
            chashes = []
            for _ in range(2):
                proc2 = run([str(taa_model), "--taa", "--all-tiles",
                             "--benchmark-frames", "16", "--frame-hash", "--no-hud"])
                m2 = re.search(r"color-hash=(0x[0-9a-f]+)", proc2.stdout)
                chashes.append(m2.group(1) if m2 else None)
            ok2 = proc2.returncode == 0 and None not in chashes and \
                chashes[0] == chashes[1]
            report("taa-color-fixed-frames textured_triangle.fvm", ok2,
                   f" ({chashes[0]})")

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
