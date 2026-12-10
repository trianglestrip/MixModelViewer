# Test assets

Binary FBX samples are **not** committed (see the root `.gitignore`: `*.fbx`).
This directory is flat: the working set lives at the top level, large
IFC/city-scale sets stay under `external/`.

## Top-level FBX

| File | What it is |
|---|---|
| `stress_310k.fbx` | 310,000-instance stress model (regenerate below) |
| `stress_multigeom.fbx` | multi-geometry stress variant |
| `ferrari.fbx` | the 51-part car used for material/transparency checks |
| `stanford-bunny.fbx` | complete upstream ASCII FBX (8,067,084 B, threejs test-models), 30k triangles |
| `occlusion_walls.fbx` | generated occlusion-test scene source |

## `stress_310k.fbx` — 310,000-instance stress model

Regenerate deterministically with:

```bash
python tools/gen_test_fbx.py assets/models/stress_310k.fbx 310000
```

Produces an ASCII FBX containing one 8-vertex / 12-triangle cube mesh plus
310,000 model nodes laid out on a 68x68x68 lattice. This is the exact scale
target of the project (310k native FBX instances).

## `external/`

Large-source sets, kept out of the flat top level: IFC originals
(`S1_architectural.ifc`, `HITOS_070308.ifc`, DigitalHub FM-*, `LargeBuilding.ifc`)
with `MODEL_CATALOG.md` / `SOURCES.md`, plus the `big/` (round-43 large
models), `city_scale/`, `gni_bim/`, `hospital/` and `new_batch/` sets.

## Removed (2026-12-10 flatten)

`lucy.fbx` and the original 81 KB `stanford-bunny.fbx` were truncated
downloads (mid-array cut; ufbx rejects them). Lucy was deleted rather
than re-fetched; the bunny was replaced with the complete upstream file
above. Small animation/character samples (`f50`, `head-69`, `mixamo`,
`samba-dancing`, `warrior`) and the `test10.fbx` stub were also removed
as unused; historical benchmark numbers that used them stay in
`docs/BENCHMARK.md`.

## Converted output

`.fvm` files are build artifacts and are ignored as well; regenerate with:

```bash
build/Release/fbx2fvm.exe assets/models/stress_310k.fbx \
    assets/output/stress_310k.fvm --instances 310000
```
(upstream converter defaults now include index dedup; add
`--no-index-dedup` to reproduce pre-§57 expanded output byte-for-byte.)
