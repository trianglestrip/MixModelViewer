# New benchmark models (2026-12-05 batch)

Four large IFC models downloaded to widen the building/industrial coverage of
the renderer benchmark set. All are gitignored (`*.ifc`, `*.zip`); re-fetch
with `build/verify/fetch_assets.py` if missing. Downloaded from GitHub
releases / raw with the resumable Python downloader (plain `curl` fails TLS
in this environment). Total downloaded: 414,744,561 bytes (396 MiB).

| File | Downloaded bytes | Source URL | Content |
|---|---|---|---|
| `S1_Federation_42.zip` | 279,148,209 | https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1_Federation_42.zip | S1 high-rise, 42 IFCs (originals/, 1,501.8 MB uncompressed): architectural, kitchens, prefab facade, structural, MEP, plumbing, precast concrete per floor, steel, anchors, geodata |
| `S1-58-BIM-4D-Blok-S1_IFC.zip` | 65,958,123 | https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1-58-BIM-4D-Blok-S1_IFC.zip | S1 4D construction-block model (484.2 MB IFC) |
| `S1-34-Jordahl-Verankeringsconsoles.zip` | 43,989,105 | https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1-34-E-S1-RWB-Jordahl-Verankeringsconsoles.zip | Precast concrete anchor brackets (249.2 MB IFC) — duplicate of the federation copy, extracted file removed to save 249 MB |
| `DigitalHub_FM-SAN_v2.ifc` | 25,178,864 | https://raw.githubusercontent.com/RWTH-E3D/DigitalHub/master/Version_2/DigitalHub_FM-SAN_v2.ifc | RWTH Aachen DigitalHub sanitary / drainage system (IFC4) |

## License / attribution

- S1 / Sixty5 models: CC BY 4.0, by Stam + De Koning Bouw, published through
  buildingSMART. The release ships `LICENSE-CC-BY-4.0.txt`, `ATTRIBUTION.txt`
  and `SOURCE-NOTICE.txt` inside each zip. See the repository release page
  and `assets/models/external/ATTRIBUTION.txt` for the full notice.
- DigitalHub (RWTH E3D): published for research and education; see the
  repository README. `assets/models/external/SOURCE-NOTICE.txt` has details.

## SHA-256 of downloaded files

```
227eef8a609519232d595118e513fb4c04ad0caa6cc0e3af5359556f37808845  S1-34-Jordahl-Verankeringsconsoles.zip
9e72ee0c579265a4427f0fe61eb844665ca0d38a50226d05ffdead7813af213d  S1-58-BIM-4D-Blok-S1_IFC.zip
0a5c45a33664891efefc2f8c6b81c0ee7fcd11e1be14f1cda6ebaaee50499b5c  S1_Federation_42.zip
0b1d6b0abd8d4cc3f5f798c7581bed2b39b40110ba6348d5470bbef646cfed79  DigitalHub_FM-SAN_v2.ifc
```

S1 zip hashes match the upstream `SHA256SUMS.txt`; SAN matches the hash
already recorded in `../SOURCES.md`.

## Verified with ifcopenshell 0.9 (`.venv`, Python 3.12)

| File | Schema | IfcProduct count |
|---|---|---|
| `O-S1-BWK-BIM architectural - BIM bouwkundig.ifc` | IFC2X3 | 16,784 |
| `BIM 4D Blok S1_IFC.ifc` | IFC2X3 | 16,319 |
| `E-S1-RWB-Jordahl-Verankeringsconsoles.ifc` | IFC2X3 | 9,512 |
| `DigitalHub_FM-SAN_v2.ifc` | IFC4 | 3,120 |

## Converted to FVM (2026-12-05, follow-up request)

10 representative IFCs from this batch were converted with
`tools/ifc2fvm.py --threads 16` on the 32 GB machine (all OK, 7m39s total):
S1_Architectural, S1_Kitchens, S1_Electrical, S1_Plumbing, S1_PrefabConcrete,
S1_SteelAnchors, S1_CurtainWall, S1_Structure, S1_4DConstruction and
DigitalHub_SAN. FVMs are in `assets/output/`; per-asset style category,
geometry/instance counts, conversion time and depth-hash verification are in
`../MODEL_CATALOG.md`. The 16 GB machine cannot tessellate S1_Combined.

## Reconversion (2026-12-05, round 28)

All IFC-derived FVMs were reconverted after the tile-AABB fix (world bounds
must use the transformed local AABB; see BENCHMARK 35). S1_Combined was
reconverted on the 32 GB machine in ~35 min including an 10.5 min
tessellation and a 631 s-equivalent conversion; the 16 GB machine still
cannot tessellate it.
