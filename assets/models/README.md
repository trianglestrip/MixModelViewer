# Test assets

Binary FBX samples are **not** committed (see the root `.gitignore`: `*.fbx`).

## `stress_310k.fbx` — 310,000-instance stress model

Regenerate deterministically with:

```bash
python tools/gen_test_fbx.py assets/models/stress_310k.fbx 310000
```

Produces an ASCII FBX containing one 8-vertex / 12-triangle cube mesh plus
310,000 model nodes laid out on a 68x68x68 lattice. This is the exact scale
target of the project (310k native FBX instances).

## Other samples

| File | Size | Source |
|---|---|---|
| `lucy.fbx` | 512 KB | `s3.us-east-1.amazonaws.com/everse.assets/common3dmodels/FBX/` |
| `stanford-bunny.fbx` | 81 KB | same source |

The upstream S3 bucket throttles to roughly 1.6 KB/s from this network, so
those two files are fetched manually rather than scripted. See `AGENTS.md`
for the full network constraint list.

## Converted output

`.fvm` files are build artifacts and are ignored as well; regenerate with:

```bash
build/Release/fbx2fvm.exe assets/models/stress_310k.fbx \
    assets/output/stress_310k.fvm --instances 310000
```

## Known-unreadable sources (2026-12-04)

`lucy.fbx` and `stanford-bunny.fbx` fail with "Failed to load" in ufbx
(fbx2fvm) - the files appear to be truncated or in an unsupported variant.
The viewer's auto-pick skips them when scanning for a default model.
