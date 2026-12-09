# Benchmark Model Catalog — visual/style coverage

The retained test set is **15 FVM models**: 12 real-world IFC buildings
(11 S1/Sixty5 disciplines + 2 RWTH DigitalHub systems, one of which overlaps
a discipline subset) and 3 synthetic stress/functional assets. Every FVM in
`assets/output/` is verified with the same command:

```
./bin/fvm_viewer.exe <fvm> --all-tiles --benchmark 3 --frame-hash --no-hud
```

`--all-tiles` activates every instance so the depth-hash is deterministic;
these hashes are the correctness baseline for any pipeline change.

## Real-world models (IFC → FVM, ifcopenshell 0.9 / fbx2fvm)

All S1 files come from `S1_Federation_42.zip` (CC BY 4.0, Stam + De Koning
Bouw via buildingSMART) unless noted. `S1_Combined` is a separate 42-discipline
merge release; the other S1 FVMs are single disciplines from the federation
zip. Conversion used `tools/ifc2fvm.py --threads 16` on the 32 GB machine.

| FVM (assets/output/) | Style category | Source IFC | Geom / Inst | FVM | Tessellate | depth-hash (`--all-tiles`) |
|---|---|---|---|---|---|---|
| `S1_Architectural.fvm` | high-rise residential architecture | O-S1-BWK-BIM architectural | 3,207 / 16,650 | 14.1 MB | 41.5 s | `0x058d259b00b6bc9b` |
| `S1_Kitchens.fvm` | interior / kitchen fit-out | BIM kitchens total | 393 / 3,099 | 9.3 MB | 16.0 s | `0x03f9a0a8135f8793` |
| `S1_Electrical.fvm` | electrical installation | O-S1-INS-E Installatie | 4,789 / 19,875 | 24.1 MB | 24.1 s | `0x9b9a9e526c0a0486` |
| `S1_Plumbing.fvm` | plumbing / sanitary | O-S1-INS-Plumbing - Sanitair | 5,604 / 22,703 | 41.9 MB | 39.5 s | `0x7d6a038a659124a9` |
| `S1_PrefabConcrete.fvm` | precast concrete structure | E-S1-RWB-Lammers-Prefab beton | 694 / 5,624 | 37.3 MB | 81.1 s | `0x656c03d7905f0133` |
| `S1_SteelAnchors.fvm` | steel connection / anchor detail | E-S1-RWB-Jordahl-Verankeringsconsoles | 2,352 / 9,492 | 33.0 MB | 123.1 s | `0x56a735ee95887f3b` |
| `S1_CurtainWall.fvm` | curtain wall / aluminium frames | E-S1-RWB-VPG-Aluminium kozijnen | 300 / 5,738 | 7.8 MB | 12.9 s | `0x4e6224a1fa4d0eb3` |
| `S1_Structure.fvm` | structural engineering | O-S1-CON-Structural engineering | 1,508 / 2,647 | 4.9 MB | 6.8 s | `0xc23ef6e32a4a47a4` |
| `S1_4DConstruction.fvm` | 4D construction sequencing | BIM 4D Blok S1_IFC (63 MB zip) | 3,821 / 16,316 | 18.7 MB | 71.0 s | `0x20d3ba5657d675f3` |
| `S1_Combined.fvm` | full 42-discipline federation (max real scene) | S1_Combined.zip (1.59 GB IFC) | 25,376 / 140,105 | 229 MB | 630.8 s | `0xb76181ef704587fc` |
| `DigitalHub_HZG.fvm` | HVAC / heating system (RWTH) | DigitalHub_FM-HZG_v2.ifc | 937 / 1,795 | 9.0 MB | 11.1 s | `0xedd1209c7773e123` |
| `DigitalHub_SAN.fvm` | sanitary / drainage system (RWTH) | DigitalHub_FM-SAN_v2.ifc | 669 / 1,034 | 13.6 MB | 42.3 s | `0xed77bfc440988389` |

## Synthetic stress / functional assets

| FVM | Style / purpose | Generator | Inst | FVM | depth-hash |
|---|---|---|---|---|---|
| `stress_310k.fvm` | medium instancing pressure | `tools/gen_test_fbx.py ... 310000` | 310,000 | 53 MB | `0xd5f9527e26868a90` |
| `stress_10m.fvm` | extreme instancing / vertex-bound pressure | `tools/gen_test_fbx.py ... 10000000` | 10,000,000 | 1.7 GB | `0xe95d1ad9f813d83d` |
| `occlusion_walls_proxy.fvm` | Hi-Z / occlusion test proxy | generated walls | ~120k tris | 23 MB | `0xf4732ad1c2124dae` |

## Style coverage map

- **Whole building, max complexity**: `S1_Combined` (539M instanced vertices).
- **Architecture envelope**: `S1_Architectural` (tower shell, 16.7k instances).
- **Interior detail**: `S1_Kitchens` (compact, high-detail per instance).
- **MEP spread**: `S1_Electrical`, `S1_Plumbing`, `DigitalHub_HZG`, `DigitalHub_SAN`.
- **Structure**: `S1_Structure`, `S1_PrefabConcrete` (large precast panels), `S1_SteelAnchors` (fine steel brackets).
- **Facade**: `S1_CurtainWall` (thin frames, high instance count / low geometry).
- **Construction sequencing**: `S1_4DConstruction` (16.3k block objects).
- **Synthetic extremes**: `stress_310k`, `stress_10m`, `occlusion_walls_proxy`.

## Verification record (2026-12-05)

All 15 FVMs loaded with `--all-tiles --benchmark 3 --frame-hash --no-hud`,
exit 0, `active=total` on every real-world model. The 10 new ones held
60.3–60.5 fps on the RTX 2060 SUPER; GL buffers 4.7–38.6 MB. Per-model logs:
`build/verify/verify_<name>.log`; conversion logs: `build/verify/conv_<name>.log`.

## Rebuild

```
python tools/ifc2fvm.py "<source.ifc>" "assets/output/<name>.fvm" --threads 16
```

The venv at `.venv` has ifcopenshell 0.9.0.post1. Source IFCs are gitignored;
provenance and SHA-256 are in `SOURCES.md` and `new_batch/SOURCES.md`.


## Reconversion (2026-12-05, round 28)

All IFC-derived FVMs above were reconverted with the fixed fbx2fvm after the
tile-AABB bug (world bounds used `t +- scale*halfDiag`, which does not contain
geometry whose local frame is off the object origin). Depth hashes above were
re-verified with `--all-tiles --benchmark 3 --frame-hash --no-hud`; all match
the previous baselines except `S1_CurtainWall`, whose old baseline had been
recorded with visible geometry wrongly culled. See BENCHMARK 35.

### Structural audit (2026-12-05, round 29)

All 15 FVMs pass a full binary audit: section directory bounds/strides/no
overlap, geometry table name/vertex/index ranges, index < vertexCount,
instance quaternion/scale/geometryId/propertyId/tileId validity, property
blob tables (== instanceCount, ranges inside the value/string pools), color
count == instanceCount, tile table contiguity (counts sum == instanceCount),
tile AABB containment (sampled), proxy count == tileCount*8 and finiteness,
plus the header AABB covering sampled instance world bounds. All PASS; every
model carries one property record per instance (the converter's
`source_mesh` self-check enforces instance/property pairing at build time).
Note: `stress_10m` predates the per-tile proxy section (proxies=0) — the
optional Hi-Z proxy path falls back to tile AABBs there. `stress_310k` and
`pipe_network_359k` were reconverted on 2026-12-06 with the feature-edge
converter (section 12 proxies + section 13 edges); their depth hashes are
unchanged, and the section/edge counts are recorded in `BENCHMARK §40`.


## Underground / utility networks (2026-12-05, round 30)

The BIM sets above are architecture/MEP-centred; buried networks were missing.
Two additions cover that workload: a real IFC 4.3 city model with KLIC
utilities, and a synthetic layered pipe grid for scale.

| FVM | Source | Geom / Inst | FVM | depth-hash (`--all-tiles`) |
|---|---|---|---|---|
| `Dordrecht_Underground.fvm` | Open-Infra-Studio `examples/dordrecht-3d` (IFC 4.3 city centre incl. 538 KLIC cables/pipes) | 7,405 / 7,725 | 20.0 MB | `0xf25da73b121a3f4b` |
| `pipe_network_359k.fvm` | synthetic `tools/gen_pipe_network_fbx.py --grid 200 --layers 3` | 5 / 358,800 | 60.7 MB | `0x694e257b0239e92d` |
| `pipe_network_1m.fvm` | synthetic `tools/gen_pipe_network_fbx.py --grid 300 --layers 4` | 5 / 1,077,600 | 182.8 MB | `0xe16cb9f435e91d79` |

Measured (RTX 2060 SUPER, `--all-tiles`, default camera): 60 fps on both pipe
models; GL buffers 20.7 MB (359k) and 62.0 MB (1m). `--validate` PASS on all
three; close-view depth hashes are identical between default / `--no-hiz` /
`--no-frustum` (culling is pixel-neutral). The generator shares four pipe
radii and one manhole shaft, so dedup has nothing to merge - the stress is
instance count, long-thin geometry and layered occlusion.

Source/licence: `OpenAEC-Foundation/Open-Infra-Studio` is GPL-3.0; the example
data is used locally for testing only (gitignored). Dordrecht was converted
with `tools/ifc2fvm.py --threads 16` (30.6 s tessellation, one product without
geometry). Synthetic FBX sources live in `assets/models` (gitignored).

## Recommended core test set (2026-12-05)

The single-discipline S1 files overlap heavily; for day-to-day regression the
following distinct scenes are enough:

| Purpose | Asset |
|---|---|
| instancing pressure | `stress_310k`, `pipe_network_359k` / `pipe_network_1m` |
| occlusion + proxies | `occlusion_walls_proxy` |
| max federated BIM | `S1_Combined` |
| MEP / electrical | `S1_Electrical`, `S1_Plumbing`, `DigitalHub_SAN` |
| envelope / thin members | `S1_Architectural`, `S1_CurtainWall` |
| city infrastructure + buried utilities | `Dordrecht_Underground` |

`S1_Kitchens`, `S1_Structure`, `S1_PrefabConcrete`, `S1_SteelAnchors`,
`S1_4DConstruction` and `DigitalHub_HZG` remain available but need not be
re-verified every round; the representative set above covers their paths.


## Backface-culling default change (2026-12-05, round 31)

Depth hashes above were re-baselined with the new default: **backface culling
is OFF** (`--backface` opts in). Real-world assets contain single-sided
surfaces (trees, terrain, pavement sheets - Dordrecht has 6,295 open meshes)
that a Navisworks-style double-sided display must keep visible; toggling
culling changed 5.6% of the window there. Closed solids are still oriented
outward at conversion (manifold check: every edge exactly twice, then signed
volume). Synthetic pipe networks were regenerated: their cap triangulation
had a broken FBX index encoding (8 degenerate triangles per cap, open
pipes); now 0 degenerate triangles and 5/5 closed meshes.

## City-scale / infrastructure additions (2026-12-09)

Downloaded real-world city/civil/industrial IFCs to cover gaps — see
`city_scale/SOURCES.md` for URLs, SHA-256 and license. Provenance: ThatOpen
`engine_web-ifc` public test set + flinker-app `ifc-sample-files` s1-v1
(CC BY 4.0). Four converted to FVM and verified (`--all-tiles --benchmark 3
--frame-hash --no-hud --offscreen`, exit 0):

| FVM | Style category | Source | Geom / Inst | FVM | depth-hash |
|---|---|---|---:|---:|---|
| `Holter_Tower.fvm` | dense high-rise tower (IFC4) | Holter Tower 10, IFC4, 61,474 products | 517 / 60,899 | 37.6 MB | `0xe01dee227b52a3b6` |
| `Viadotto_Acerno.fvm` | motorway viaduct / civil infra (IFC4X3_ADD2) | ACCA/MINnD, CC BY 4.0 | 732 / 6,534 | 36.6 MB | `0x3527084c95136f8a` |
| `City_3dBAG.fvm` | city building footprints | S1-49 OMG_KS_3dBAG | 821 / 821 | 5.0 MB | `0xbae8aa971759a83f` |
| `City_BGT.fvm` | city terrain / roads / water | S1-53 OMG_KS_BGT | 3,779 / 3,780 | 19.1 MB | `0xd8baab58b2dc8282` |

Also downloaded but **not converted** (format coverage / need a newer parser):
`advanced_model.ifc` (IFC2X3, 14.4k products), `ifcbridge-model01.ifc`
(IFC4X2 — ifcopenshell 0.9 unsupported), and the S1 Revit-2018-exported
prefab-concrete IFC (164.5 MB) plus BAG/cadastre/zoning city IFCs in
`city_scale/extracted/`.

Coverage note: no single large "city-scale IFC" exists — IFC is per-asset;
the volume-level city data (3DBAG 10M buildings, Dutch GWSW sewer) is
CityGML/GeoPackage and needs a separate converter. The only open real 3D KLIC
underground-utility delivery remains Dordrecht (already in the set).

## Large-IFC / high-triangle additions (2026-12-09)

Sources and full measurements: `hospital/SOURCES.md`, `gni_bim/SOURCES.md`.
Both downloaded without login (HuggingFace `ifc-bench` CC BY 3.0, Zenodo GNI
CC BY 4.0) and converted with `tools/ifc2fvm.py --threads 16`.

| FVM group | Source IFC bytes | What it stresses | Peak drawn tris (single asset) |
|---|---:|---|---:|
| `Hospital_{arc,mech,sprinkle,plumb,str,elec,fire}.fvm` | 224 MB (7 IFC4 disciplines, 149,822 products) | real multi-discipline MEP geometry (pipes/ducts); 7-scene federation | 5.84 M (plumb), ~19.1 M summed |
| `GNI_Model6_Complex.fvm` | **561.8 MB** (10.9 M entities, 3.07 M IfcFace) | **IFC parse / RAM / mmap** — authors' own machine could not load it; 235 s conversion, ~6 GB RSS | 3.49 M |
| `GNI_Model{1,2,5}.fvm` | 187 / 106 / 77 MB | repeated-component instancing (34k instances in model_1) | 6.71 M (model_1) |

Key finding: **IFC byte size does not track triangle count**. The 561 MB GNI
model only yields 3.49 M tris at default tessellation (0 failed shapes; a
fine-deflection A/B changed it by just +2.6%). Largest real-scene triangle
counts remain `S1_Combined` (~59.9 M) and synthetic `stress_10m` (~109 M).
The hospital set is the best available real "dense geometry" benchmark; its
MEP disciplines average ~11–97 k tris/product versus S1's ~2 k.
