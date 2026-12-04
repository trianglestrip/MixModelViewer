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
