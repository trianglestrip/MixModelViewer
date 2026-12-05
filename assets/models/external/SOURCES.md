# External FBX Models — Provenance

Downloaded for the renderer benchmark project. All files are **binary FBX**
(verified by the `Kaydara FBX Binary  \x00\x1a\x00` magic header) and were
fetched from `raw.githubusercontent.com` (no login / API key required).
Download speeds were 0.2–2.7 MB/s; sizes match the GitHub object metadata
(Content-Length), so no truncation.

| File | Size (bytes) | Source URL | License / Attribution | Content |
|---|---|---|---|---|
| ferrari.fbx | 11,203,904 | https://raw.githubusercontent.com/threejs/test-models/master/FBX/ferrari.FBX | Repo: MIT ("All models are MIT licensed unless otherwise noted"); original model: Ferrari 458 Italia asset used by the three.js community demos | High-detail car (vehicle) with wheels/body parts, ~595k vertices |
| samba-dancing.fbx | 3,681,360 | https://raw.githubusercontent.com/threejs/test-models/master/FBX/Samba%20Dancing.fbx | Repo: MIT; original: Mixamo "Samba Dancing" sample character | Skinned character with dance animation |
| f50.fbx | 3,147,408 | https://raw.githubusercontent.com/threejs/test-models/master/FBX/f50.FBX | Repo: MIT | Vehicle model ("f50") |
| mixamo.fbx | 3,080,384 | https://raw.githubusercontent.com/mrdoob/three.js/dev/examples/models/fbx/mixamo.fbx | three.js repo: MIT (code); model: Mixamo sample character | Skinned character |
| head-69.fbx | 2,082,668 | https://raw.githubusercontent.com/mrdoob/three.js/dev/examples/models/fbx/Head_69.fbx | three.js repo: MIT (code) | Character head model |
| warrior.fbx | 2,052,864 | https://raw.githubusercontent.com/mrdoob/three.js/dev/examples/models/fbx/warrior/Warrior.fbx | three.js repo: MIT (code); original: Mixamo "Warrior" character (external texture `100820_kl_npc_d_512.png` in the same upstream folder) | Rigged warrior character |

Total: 25,248,588 bytes (~24.1 MB).

## SHA-256

```
d86ace7e39ddf483b68720214b8285e2a596c7287f07cff463b843bb546d9735  f50.fbx
5c20b8717200665b04c603107648fff4b3febb3870755cff125784e21fcbb8da  ferrari.fbx
a2dc2123f49667d0f8881fa079b68be6fc054d36b31bbaf4d94fdcbc76acbfa2  head-69.fbx
062bfc75d03a68b8a4aaa4cae6d50c6624bef45684df8aca5302ab1023e27d6c  mixamo.fbx
b9003ee562c87bf03051c3a502411b0808d3513f1d74a2011f7530d9f067069f  samba-dancing.fbx
f00e5b65fface7d30beeb96b7469f129809810020b694af53c7e25affcb6762c  warrior.fbx
```

## Notes on rejected / unavailable sources

- `threejs/test-models` `FBX/stanford-bunny.fbx` (8.07 MB): downloaded, but
  header is `; FBX 7.5.0 project file` — an **ASCII** FBX, not binary; deleted.
- ufbx `data/` test FBX files: all under ~1 MB (largest `synthetic_id_collision`
  658 KB) — too small for a renderer benchmark.
- assimp `test/models/FBX/`: largest is 390 KB — too small.
- BabylonJS/Assets `meshes/fbx/test_plate_embedded.fbx` (2.23 MB): usable but
  synthetic test geometry; skipped in favor of real-world content.
- Intel Sponza 2022 (contains FBX among 3ds Max/USD/glTF formats): 3.71 GB zip
  from `cdrdv2.intel.com` — far above the ~300 MB budget, and the base-scene
  link has a known "access denied" issue. Not downloaded.
- quaternius.com (CC0 packs with FBX): TLS connection blocked in this
  environment (curl exit 35). Not downloaded.
- Autodesk FBX SDK sample downloads: require developer login. Not used.

## IFC BIM sources (DigitalHub, RWTH Aachen)

Real-world building services models (not FBX; consumed via `tools/ifc2fvm.py`,
which tessellates with ifcopenshell 0.9 and chains the repo's `fbx2fvm.exe`).
Fetched from `raw.githubusercontent.com` (repo: RWTH-E3D/DigitalHub, master).

| File | Size (bytes) | Content |
|---|---|---|
| DigitalHub_FM-SAN_v2.ifc | 25,178,864 | Sanitary / drainage system of the RWTH DigitalHub building |
| DigitalHub_FM-HZG_v2.ifc | 20,890,415 | Heating / HVAC system of the RWTH DigitalHub building |

License: RWTH-E3D/DigitalHub publishes the models for research and education
(see the repo README). Not committed to this repo (large files; `.gitignore`
covers `*.ifc`) - re-download or point `ifc2fvm.py` at any other IFC.

## SHA-256

```
0b1d6b0abd8d4cc3f5f798c7581bed2b39b40110ba6348d5470bbef646cfed79  DigitalHub_FM-SAN_v2.ifc
a5603e8f6aa4cbf63aece92f92f503e9a578702d8fe96a6d4661490f1843710d  DigitalHub_FM-HZG_v2.ifc
```
## IFC BIM sources

| File | Size | Source | License | Content |
|---|---|---|---|---|
| HITOS_070308.ifc | 64,095,402 | RWTH Aachen DigitalHub | CC attribution per hub release | HITOS hospital building, 298x98x43 m, 2593 products |
| DigitalHub_FM-HZG_v2.ifc | 20,890,415 | RWTH Aachen DigitalHub | CC attribution per hub release | DigitalHub facility management HZG, 69.8x34.2x17.3 m |
| DigitalHub_FM-SAN_v2.ifc | 25,178,864 | RWTH Aachen DigitalHub | CC attribution per hub release | DigitalHub facility management SAN, 56.6x25.4x10.2 m |
| S1_architectural.ifc | 342,657,851 | https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1-01-O-S1-BWK-BIM-architectural---BIM-bouwkundig.zip | CC BY 4.0 (S1/Sixty5 by Stam + De Koning Bouw, published through buildingSMART) | S1/Sixty5 tower, architectural discipline, 16650 products |

S1_Combined (1.59 GB IFC, all 42 disciplines merged) was evaluated and
rejected for this 16 GB workstation: ifcopenshell reached 5.3 GB RSS with
870 MB system memory free and the conversion was killed. The per-discipline
S1-01 zip (62 MB) converts in 102 s with the streaming parallel iterator.

## Large-model benchmark set (re-fetched 2026-12-04, 32 GB / i7-13700F)

Fresh clone has none of the assets above. Re-download with a resumable
stream (`build/verify/fetch_assets.py` was used; plain `curl` fails TLS here).

| File | Size (bytes) | Source | License |
|---|---|---|---|
| `O-S1-BWK-BIM architectural - BIM bouwkundig.ifc` | 342,657,851 | `https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1-01-O-S1-BWK-BIM-architectural---BIM-bouwkundig.zip` (62,271,700 B zip) | CC BY 4.0 (S1 by Stam + De Koning Bouw, via buildingSMART) |
| `DigitalHub_FM-SAN_v2.ifc` | 25,178,864 | `https://raw.githubusercontent.com/RWTH-E3D/DigitalHub/master/Version_2/DigitalHub_FM-SAN_v2.ifc` | RWTH E3D research/education release |
| `DigitalHub_FM-HZG_v2.ifc` | 20,890,415 | `.../Version_2/DigitalHub_FM-HZG_v2.ifc` | same |
| `stress_310k.fbx` (generated) | 59,904,871 | `python tools/gen_test_fbx.py assets/models/stress_310k.fbx 310000` | generated |
| `stress_1m.fbx` (generated) | 194,527,344 | `python tools/gen_test_fbx.py assets/models/stress_1m.fbx 1000000` | generated |

SHA-256:

```
e91ddbbd672bbde946af14631de4c732f0cf8a7cfae5dbbf06fbeab03b5c46df  O-S1-BWK-BIM architectural - BIM bouwkundig.ifc
0b1d6b0abd8d4cc3f5f798c7581bed2b39b40110ba6348d5470bbef646cfed79  DigitalHub_FM-SAN_v2.ifc
a5603e8f6aa4cbf63aece92f92f503e9a578702d8fe96a6d4661490f1843710d  DigitalHub_FM-HZG_v2.ifc
2414b5171683be6a93d23d8566874725b6cee3b01ffa0dc0c25339371e250406  stress_310k.fbx
077c7cdb9bc93d5b5a93dc6130245553072692639fbe346701cad2088d4abaf9  stress_1m.fbx
```

### Conversion (ifcopenshell 0.9.0.post1 in `.venv` py3.12, `--threads 16`)

| Asset | Input | Tessellate (IFC->FBX) | FBX->FVM | FVM out | Geometries / instances |
|---|---|---|---|---|---|
| S1 architectural | 342.7 MB | 33.9 s (FBX 11.9 MB after dedup) | 0.30 s | 14.1 MB | 3,207 / 16,650 |
| DigitalHub SAN | 25.2 MB | 23.5 s | 0.3 s | 13.6 MB | 669 / 1,034 |
| DigitalHub HZG | 20.9 MB | 11.1 s | 0.2 s | 9.4 MB | 937 / 1,795 |
| stress_310k | 59.9 MB | - | 1.45 s | 55.0 MB | 1 / 310,000 |
| stress_1m | 194.5 MB | - | 4.97 s | 177.8 MB | 1 / 1,000,000 |

### Display (RTX 2060 SUPER 8 GB, vsync-capped 60 fps)

| Asset | FVM load | GL buffers | Draw calls | GPU cull | Draw | `fbx_direct` GL | `fbx_direct` load |
|---|---|---|---|---|---|---|---|
| S1 architectural | 0.1 ms | 12.1 MB | 1 | 0.021 ms | 0.014 ms | 115.0 MB | 402 ms |
| stress_310k (`--all-tiles`) | 0.1 ms | 16.6 MB | 1 | 0.065 ms | 0.013 ms | 260.2 MB | 1,554 ms |
| stress_1m (`--all-tiles`) | 0.1 ms | 53.5 MB | 1 | 0.153 ms | 0.016 ms | 839.2 MB | 5,256 ms |

`--validate` passes on S1 (cull-outputs 16,646/16,646; hide-instance 16,645).
Both paths hold 60 fps on this GPU; the gap is load time (mmap vs bake+upload)
and resident GL memory (15.7x at 1M instances).

## 100M+ vertex class (2026-12-04, second pass)

Two assets push the pipeline past a hundred million vertices. Both live in
gitignored paths; the IFC is a 285 MB zip that unpacks to 1.59 GB.

| File | Size | Source |
|---|---|---|
| `S1_Combined.ifc` | 1,589,948,189 | `https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1_Combined.zip` (285.2 MB) |
| `stress_10m.fbx` (generated) | 1,990,370,417 | `python tools/gen_test_fbx.py assets/models/stress_10m.fbx 10000000` |

`S1_Combined` is all 42 S1 disciplines merged (140,105 products, 25,376 unique
geometries after dedup). Conversion on this 32 GB machine: **630.8 s** total
(ifcopenshell tessellation dominates; fbx2fvm itself 7.7 s), intermediate FBX
183 MB, FVM 239.3 MB. The 16 GB machine this project was developed on could
not finish it (see the rejection note above).

Conversion, 10M synthetic: 79.3 s (ASCII FBX parse 66.4 s), FVM 1,714.9 MB.

### Vertex accounting (new HUD rows)

The Statistics panel now reports `src` (unique geometry), `inst` (instances
unwrapped) and `drawn` (submitted this frame after culling/streaming), for
both vertices and triangles. Same numbers are printed at benchmark end as
`[fvm_viewer] vertices: src=... inst=... drawn=... | tris: ...`.

| Asset | Vertices src | Vertices inst | Vertices drawn | Tris drawn | fps |
|---|---|---|---|---|---|
| S1 architectural | 2,738,745 | 15,028,659 | 15,012,981 | 1,668,109 | 60.9 |
| stress_310k | 108 | 33,480,000 | 32,481,216 | 3,609,024 | 60.5 |
| stress_1m | 108 | 108,000,000 | 104,608,800 | 11,623,200 | 60.9 |
| S1_Combined | 53,251,947 | 539,019,639 | 539,002,917 | 59,889,213 | 43.6 |
| stress_10m | 108 | 1,080,000,000 | 931,242,312 | 103,471,368 | 9.1 |

Measured with `--all-tiles --benchmark 2..5` on the RTX 2060 SUPER. The 10M
case is vertex-bound: 931M drawn vertices at 9.1 fps, GPU cull 1.85 ms,
534.5 MB of GL buffers, 1.2 GB RSS (mmap-backed FVM).

## Retained benchmark set (2026-12-04, after cleanup)

Only five assets are kept for the ongoing benchmark suite: `S1_Combined.ifc`,
`DigitalHub_FM-HZG_v2.ifc`, `stress_310k.fbx`, `stress_10m.fbx` and
`occlusion_walls.fbx` (plus their `.fvm` outputs). The intermediate S1
architectural IFC, DigitalHub SAN and stress_1m were removed after the
proxy/Hi-Z rounds - they added no coverage beyond the retained set. See
BENCHMARK.md section 21.


## Dordrecht underground utilities (2026-12-05)

`dordrecht/dordrecht-3d.ifczip` from
https://github.com/OpenAEC-Foundation/Open-Infra-Studio
(`examples/dordrecht-3d`, IFC 4.3, 12.5 MB zipped / 63.8 MB IFC). City centre
of Dordrecht (700 x 560 m) with BGT/BAG buildings, pavement, and a KLIC
utility delivery (538 cables/pipes of 8 network operators) modelled as buried
tubes and manholes. Repository licence: GPL-3.0. Used locally as a test asset
only (gitignored).
