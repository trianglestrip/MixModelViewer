# City-scale / infrastructure benchmark models (2026-12-09)

Real-world models added to cover the **city-scale**, **civil infrastructure**
and **industrial Revit-export** gaps the earlier S1/DigitalHub set did not
cover. All are no-login direct downloads; raw sources are gitignored (`*.ifc`,
`*.zip`, `*.ifczip`), converted FVMs live in `assets/output/`.

## Downloaded sources

| File | Size (bytes) | Source URL | Content / license |
|---|---:|---|---|
| `Holter_Tower.ifczip` | 30,805,675 | `https://raw.githubusercontent.com/ThatOpen/engine_web-ifc/main/tests/ifcfiles/public/ISSUE_053_20181220Holter_Tower_10.ifczip` | IFC4 tower, 61,474 products / 108k meshes. web-ifc public test set; each file keeps its original (community) license. Unpacks to 177.5 MB IFC. |
| `Viadotto_Acerno.ifc` | 33,045,484 | `https://raw.githubusercontent.com/ThatOpen/engine_web-ifc/main/tests/ifcfiles/public/Viadotto%20Acerno.ifc` | **IFC4X3_ADD2** motorway viaduct (ACCA/MINnD), 7,051 products — alignments, linear placements, sweeps. CC BY 4.0 (via buildingSMART). |
| `ifcbridge-model01.ifc` | 15,171,642 | `https://raw.githubusercontent.com/ThatOpen/engine_web-ifc/main/tests/ifcfiles/public/ifcbridge-model01.ifc` | IFC4X2 bridge. NOTE: ifcopenshell 0.9 cannot parse IFC4X2 — kept as a format-coverage fixture, not converted. |
| `advanced_model.ifc` | 35,309,937 | `https://raw.githubusercontent.com/ThatOpen/engine_web-ifc/main/tests/ifcfiles/public/advanced_model.ifc` | IFC2X3 complex building, 14,369 products / 133 walls. web-ifc test set. |
| `S1-35-...-rvt2018.zip` | 30,907,291 | `https://github.com/flinker-app/ifc-sample-files/releases/download/s1-v1/S1-35-E-S1-RWB-Lammers-Prefab-beton_rvt2018.zip` | Prefab concrete (164.5 MB IFC, 6,407 products) — a **Revit 2018 export** in the S1 federation. CC BY 4.0. |
| `S1-49-OMG_KS_3dBAG.zip` | 2,939,063 | same release, `S1-49-OMG_KS_3dBAG.zip` | **City-scale**: 3D BAG building footprints (15.7 MB IFC, 824 products). CC BY 4.0. |
| `S1-50-OMG_KS_BAG.zip` | 1,067,657 | same release, `S1-50-OMG_KS_BAG.zip` | City BAG building registry (8.7 MB IFC, 1,111 products). |
| `S1-51-OMG_KS_BGT-Paal.zip` | 366,285 | same release | City BGT poles (2.6 MB, 1,054 products). |
| `S1-52-OMG_KS_BGT-Vegetatieobject.zip` | 454,311 | same release | City BGT vegetation (3.1 MB, 1,304 products). |
| `S1-53-OMG_KS_BGT.zip` | 2,650,201 | same release | **City terrain/roads/water** (13.8 MB IFC, 3,783 products). |
| `S1-54-OMG_KS_BRK-Perceel.zip` | 313,313 | same release | Cadastral parcels (1.8 MB, 435 products). |
| `S1-56-OMG_KS_Ruimtelijkeplannen-Enkelbestemming.zip` | 722,906 | same release | Zoning plan areas (3.4 MB, 168 products). |
| `S1-57-OMG_KS_Ruimtelijkeplannen-Maatvoering.zip` | 175,116 | same release | Zoning dimensions (0.9 MB, 210 products). |

Manifest for exact per-model SHA-256 / URLs: `build/verify/S1_manifest.json`
(downloaded from the same release).

## SHA-256 (archives)

```
c4147bc5c74aa537ebed1a23c65dcd08a7f22b77a98a66f921ecc0057662f807  S1-35-E-S1-RWB-Lammers-Prefab-beton_rvt2018.zip
2bd2e74bec27e64ca336c6268a7457e1ff9a55fd78987a0edc1989dcbe0e9625  S1-49-OMG_KS_3dBAG.zip
a1f43dd8e28714a93164fdd096e90aa21f5c3843e0db1abc5dcaa73f11414cdf  S1-50-OMG_KS_BAG.zip
f36f58f7ea96dce620921b7db3ef2b5add89da2d349c689700dd8de3aef6b3b7  S1-51-OMG_KS_BGT-Paal.zip
ac158488b8c68fe120e22bfad73f03b3323fedbf80903657f3535d03cdc46175  S1-52-OMG_KS_BGT-Vegetatieobject.zip
149b232c7e8cae87a918bad339640d0d8975d2908b8684b0d9a86c452d787e43  S1-53-OMG_KS_BGT.zip
5f1380ed2e0f09246694804f889101a57bc9dfcfdf90743f7540a8febb08995f  S1-54-OMG_KS_BRK-Perceel.zip
224c8186f7ac83bb0470856d12d826912c6875df0a119d55153fffca3d042b0d  S1-56-OMG_KS_Ruimtelijkeplannen-Enkelbestemming.zip
36e726cb4cda2520377b4118f8d02cd284be9100dc6576bbfdab1f11fba58ef3  S1-57-OMG_KS_Ruimtelijkeplannen-Maatvoering.zip
369b482dee0a277354e64dec7ea15b957bbb21a0f4cbf05478050f62fc0dde12  Holter_Tower.ifczip
b6a1cf1b8ff01a810efdcc2af0c766bcbbcdc1b76d4e226c5d4882f65166506e  Viadotto_Acerno.ifc
3c822eed72ab588697f3f4d4c2b074d1bb888802f877218c769845180f2b7ad2  advanced_model.ifc
09e76df5ab48b726c0d21786f2b4c3417a7600251c99f40eb883718a1e0d2c57  ifcbridge-model01.ifc
```

## Converted FVMs (`assets/output/`, gitignored)

| FVM | Source | Geom / Inst | FVM | depth-hash (`--all-tiles --frame-hash`) | Notes |
|---|---|---:|---:|---|---|
| `Holter_Tower.fvm` | Holter Tower IFC4 | 517 / 60,899 | 37.6 MB | `0xe01dee227b52a3b6` | 60 fps class; 2.59M tris drawn; dense single-tower geometry |
| `Viadotto_Acerno.fvm` | IFC4X3_ADD2 viaduct | 732 / 6,534 | 36.6 MB | `0x3527084c95136f8a` | 2.77M tris drawn; linear/alignment geometry, thin spans |
| `City_3dBAG.fvm` | 3D BAG buildings | 821 / 821 | 5.0 MB | `0xbae8aa971759a83f` | city building footprints; 33k tris |
| `City_BGT.fvm` | BGT terrain/roads | 3,779 / 3,780 | 19.1 MB | `0xd8baab58b2dc8282` | city ground/road/water surfaces |

Conversion: `.venv/Scripts/python.exe tools/ifc2fvm.py <ifc> <fvm> --threads 16`
(ifcopenshell 0.9.0.post1). All four converted cleanly and rendered with
`--all-tiles --benchmark 3 --frame-hash --no-hud --offscreen`, exit 0.

## Gaps / not downloaded

- **No city-scale IFC exists as a single large file** — IFC is a per-asset
  schema. The largest open federations are S1 (already have) and Holter Tower.
  True city volume lives in CityGML/GeoPackage (3DBAG 10M buildings, Dutch
  sewer systems, opencitymodel) which the repo's IFC/FBX pipeline cannot eat
  without a CityGML→FBX converter.
- **KLIC underground utilities in IFC**: the only openly accessible real 3D
  KLIC delivery is Dordrecht (already have, `dordrecht/dordrecht-3d.ifc`,
  538 cables/pipes). GWSW (Dutch sewer, 170 municipalities) serves CityGML/GML
  via an interactive WFS API (`apps.gwsw.nl`) and PDOK GeoPackage — not a
  direct static download, deferred.
- **RVT native**: Autodesk proprietary, no public large sample; the closest is
  the S1-35 Revit-2018-exported IFC above.
- **DXF**: 2D/CAD linework, low benchmark value for this instanced renderer;
  skipped.
