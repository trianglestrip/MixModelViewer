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

- Format: `.fvm` custom binary. Geometry is quantized (int16 positions) and
  oct-encoded (int8 normals). Instances reference a shared geometry and store
  a compact transform; property data is held in a CPU-side side table.
- Rendering: GPU-driven. A compute shader performs frustum + visibility
  culling, builds compact draw lists and indirect draw commands; the draw pass
  uses `glMultiDrawElementsIndirect`. No per-instance CPU draw calls.
- Progressive rendering: instances are bucketed into spatial tiles and
  uploaded/activated in priority order across frames, with a per-frame budget.
- Picking: a separate ID render target (R32UI); read back one pixel on click,
  map instance ID to metadata via the CPU-side property table.
- Concurrency: TaskFlow 3.11 for FBX parsing, tile building and property table
  construction. OSG draw thread issues GL calls only.
- Code/comment language: English. User-facing replies: Simplified Chinese.

## 5. User preferences

- Conclusions first, then structured reasoning; tables are welcome.
- Absolute paths in tool calls.
- Verify every build with a real compile; never report uncompiled frameworks as done.
- Long-running downloads/tests must run in background.
- No git push without explicit approval.
- Record durable decisions in this file and in `.workbuddy/memory/`.

## 6. Current status (2026-12-02, verified end-to-end)

- FVM v2 format, FBX->FVM converter (ufbx + TaskFlow), GPU cull/draw/pick
  pipeline, progressive scheduler and property query are all implemented and
  wired into the viewer.
- 310k-instance synthetic FBX (59.9 MB) converts to 34 MB FVM in ~1.9 s;
  100% of nodes map to instances.
- Viewer runs its own explicit clear -> cull -> draw -> swap loop using OSG only
  for context creation and events. A custom orbit camera and HUD are included.
- Picking verified: 5/5 sampled coordinates returned valid instance IDs and
  property records. H hides, R restores, P prints properties.
- Benchmark (10 s, full 310k visible, Intel Iris Xe): **88.4 fps**, 11.3 ms
  average frame, 1 draw call, ~289 MB RSS. See `docs/BENCHMARK.md`.
- Earlier ~1,900 fps figure was invalid (indirect draw was not bound) and has
  been superseded. Do not reuse it.
- Known limitations:
  - GL context runs on Intel iGPU; target-GPU numbers must be measured on
    RTX 2060 / Quadro RTX 6000.
  - GPU util / VRAM from `nvidia-smi` describe MX550, not the active renderer.
  - Vertex data is dequantized to float at upload; raw int16/oct decode in the
    vertex shader is the top optimization item.
  - Property table uses `unordered_map<string,string>` (large RSS); flat string
    blob + offsets is planned.
  - No true downloaded large FBX: the S3 sample source is rate-limited to
    ~1.6 KB/s. `stress_310k.fbx` is generated locally (59.9 MB).
