# fbxViewer - Agent Instructions

## 1. Project goal

Build a C++20 / OSG 3.6.x / OpenGL 4.6 GPU-driven renderer that converts FBX
assets into a custom compact format, then displays **310k native FBX instances**
with:

- per-instance visibility toggling,
- GPU picking,
- per-instance property queries,
- progressive / streaming rendering,
- Navisworks-like display quality with low RAM/VRAM footprint.

## 2. Environment (verified 2026-12-02)

| Item | Value |
|---|---|
| Workspace | `D:/gitProject/fbxViewer` |
| OS | Windows, shell: Git Bash |
| CPU compiler | MSVC 14.44.35207 / VS2022 (D:/VS2022), C++20 |
| CMake | 3.31, Visual Studio 17 2022 generator, x64 |
| OSG | 3.6.5, vcpkg `D:/vcpkg/installed/x64-windows`, MSVC ABI |
| OpenGL | 4.6 Core confirmed (Intel Iris Xe, 32.0.101.7088) |
| Target GPUs | RTX 2060 / Quadro RTX 6000 |
| Local test GPU | NVIDIA MX550 2 GB + Intel Iris Xe (lower spec than target) |
| Local libs | GLM, meshoptimizer, zlib1, TaskFlow 3.11 (Filament vendored), ufbx (vendored) |

### Build

```bash
cmake -S D:/gitProject/fbxViewer -B D:/gitProject/fbxViewer/build \
  -G "Visual Studio 17 2022" -A x64 \
  -DOSG_ROOT="D:/vcpkg/installed/x64-windows"
cmake --build D:/gitProject/fbxViewer/build --config Release
```

Note: Ninja generator fails because `rc.exe` is not on PATH in this shell;
use the Visual Studio generator.

## 3. Network constraints

- `curl` to `github.com` / `raw.githubusercontent.com` fails TLS in Git Bash.
- Python `urllib` with `ssl.CERT_NONE` and retries works for GitHub raw / releases
  and HuggingFace, but may stall; prefer small chunked downloads and verify sizes.
- npm registry and PyPI are reachable.

## 4. Architecture decisions

- Format: `.fvm` custom binary (v3). Geometry is quantized (int16 positions)
  and oct-encoded (int8 normals). Instances reference a shared geometry and
  store a compact transform; property data is held in a flat blob inside the
  file. The section directory is serialised **field by field in little endian**
  - never by struct copy - so the wire format does not depend on compiler
  padding.
- Load: the file is memory mapped (`CreateFileMapping` + `MapViewOfFile`) and
  the mapped pointers are handed straight to `glBufferData`. No intermediate
  copy of the bulk arrays. 40.9 MB loads in 0.2-0.7 ms.
- Rendering: GPU-driven. A compute shader performs frustum + visibility
  culling, builds compact draw lists and indirect draw commands; the draw pass
  uses `glMultiDrawElementsIndirect`. No per-instance CPU draw calls.
- Geometry id travels in the indirect command's `baseInstance` and reaches the
  vertex shader through `gl_BaseInstance`, so one draw call covers thousands
  of geometries.
- Per-frame reset: a reset compute shader zeroes only the field the cull
  shader mutates (`commands[g].instanceCount`). Doing it on the CPU stalls the
  pipeline on the in-flight draw.
- Cull outputs live in an 8-slot ring; the HUD reads a slot whose
  `glFenceSync` has already signalled, so the readback never stalls the loop.
- Picking: a **1x1** R32UI target with a projection skewed onto the cursor
  pixel, instead of a full-size id buffer.
- Progressive rendering: instances are bucketed into spatial tiles and
  activated in priority order across frames, with a per-frame budget.
- Concurrency: Taskflow 3.11 for the converter's geometry / quantisation /
  instance stages. `UfbxThreadPool` bridges ufbx's own thread pool to
  `std::thread`.
- Correctness gate: `fvm_viewer --validate` asserts that the per-geometry
  visible counts agree with the indirect draw commands and that no geometry
  overflows its compact list. Run it after any change to the cull or reset
  path.
- Code/comment language: English. User-facing replies: Simplified Chinese.

## 5. User preferences

- Conclusions first, then structured reasoning; tables are welcome.
- Absolute paths in tool calls.
- Verify every build with a real compile; never report uncompiled frameworks as done.
- Long-running downloads/tests must run in background.
- No git push without explicit approval.
- Record durable decisions in this file and in `.workbuddy/memory/`.

## 6. Current status (2026-12-03, round 3, verified end-to-end)

- FVM v3 format (now with a spatial tile table section), FBX->FVM converter
  (ufbx + Taskflow + Morton tiling), two-phase GPU cull (tile AABB pre-pass +
  sub-chunked instance pass), progressive scheduler, property query and the
  1x1 pick target are all implemented and wired into the viewer.
- 310k-instance synthetic FBX (59.9 MB) converts to a ~41 MB FVM in ~1.9 s;
  100% of nodes map to instances. The ufbx parse is ~85% of that time.
- The viewer loads the FVM through mmap in 0.2-0.7 ms and runs its own
  `clear -> reset -> tile-cull -> instance-cull -> draw -> swap` loop using
  OSG only for context creation and events.
- Benchmark on the local Intel Iris Xe, full 310k visible: **~109 fps**,
  ~9.2 ms average frame, 1 draw call, ~121 MB peak RSS. The spatial tile
  cull is correct (validate + pick + hide gates pass on tile and legacy
  files) but net-neutral-to-negative on this iGPU; see `docs/BENCHMARK.md`
  section 9 for the measurement protocol, the verdict and the ruled-out
  hypotheses. Convert with `--tile-size 0` for iGPU-only workflows.
- `--validate` is the correctness gate for the cull/reset path; `--pick-test`
  and the hide-one-instance regression run on both synthetic scenes.
- Round-3 additions: GPU-side cull timing (GL_TIME_ELAPSED + GL_TIMESTAMP
  pair), `--orbit-distance-scale` and `--tile-size` flags, `fvm_viewer
  --validate` extended with the submitted-instances check.
- Real-asset smoke test: six external FBX files (vehicles, Mixamo characters,
  head scan; see `assets/models/external/SOURCES.md`) convert and render;
  ferrari at 441.7 fps with all gates passing.
- Known limitations:
  - GL context runs on Intel iGPU; target-GPU numbers must be measured on
    RTX 2060 / Quadro RTX 6000 - in particular the tile-cull verdict (BENCHMARK
    9.6), where the Intel driver shows a per-group overhead the legacy path
    does not.
  - GPU util / VRAM from `nvidia-smi` describe the MX550, not the active
    renderer, so they are reported as unavailable.
  - No material support yet (bindless material table is on the backlog).
  - iGPU single-run benchmark variance is +-10-15%; use the interleaved
    3-run median protocol from BENCHMARK 9.3.
  - Converter mesh conditioning / geometry dedup (PARITY_ROADMAP 3.2/3.3) and
    occlusion culling (4.3) are the next P1/P2 items.

## 7. Git workflow

- Remote `origin` = `https://github.com/trianglestrip/MixModelViewer.git`.
- HTTPS push can fail with `send-pack: unexpected disconnect`; fall back to
  SSH: `git push git@github.com:trianglestrip/MixModelViewer.git <branch>`
  (`~/.ssh/id_ed25519` is configured for the `trianglestrip` account).
- Always verify the remote actually contains the commit after pushing
  (`git ls-remote` or the GitHub API), not just that the push command exited 0.
- Do not push without explicit approval from the user.
