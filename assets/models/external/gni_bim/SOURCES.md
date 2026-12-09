# GNI BIM Dataset — heavy IFC parse stress (2026-12-09)

TUM Georg Nemetschek Institute BIM dataset (Zenodo DOI 10.5281/zenodo.19722011,
**CC BY 4.0**). Downloaded `2026_BIMprojects.zip` (221,053,555 bytes) from
`https://zenodo.org/api/records/19722012/files/2026_BIMprojects.zip/content`
(SHA-256 `72aa9c584d1ccbc8ccc69dccbb32d91047cc15cc2631f4a6fcac3bef89e34781`).
Contains 16 IFCs from student team projects; the largest — `model_6_arc.ifc`,
**561.8 MB** — is described by the dataset authors as too large to load on
their own machine. This is the extreme **IFC parse / memory** stress asset.

## Extracted and converted

| Source IFC | Size | Products | Converted FVM | tris (drawn) | depth-hash |
|---|---:|---:|---:|---:|---|
| `model_6_arc.ifc` | 561.8 MB | 981 (921 with representation) | 231.6 MB | 3,494,933 | `0x91c91e6aeb351d95` |
| `model_1_arc.ifc` | 187.0 MB | — | 57.4 MB (34,099 inst) | 6,713,274 | `0x823c3809f6514795` |
| `model_2_arc.ifc` | 105.7 MB | — | 46.0 MB (550 inst) | 811,630 | `0x06af1b96b757aaf5` |
| `model_5_arc.ifc` | 76.6 MB | — | 32.1 MB (3,044 inst) | 4,152,678 | `0x39aac9a028505743` |

`model_6_arc.ifc` entity scan: ~10.9 M entities total, of which **3,070,953
IfcFace** (IFC2X3) — extremely dense BREP. Full conversion took **235 s**
(196.9 s tessellation), peaked at ~6 GB RSS. All four FVMs render clean
(`--all-tiles --benchmark 2 --frame-hash --no-hud --offscreen`, exit 0).

## Finding: IFC byte size != triangle count

Despite 561 MB / 10.9 M entities / 3.07 M IfcFace, `model_6` tessellates to
only **3.49 M triangles** with ifcopenshell 0.9's default mesher settings
(`shapes ok=920 failed=0` — no geometry was dropped). A/B experiment
(`build/verify/fine_tessellate_test.py`, 50 products) tightening
`mesher-linear-deflection` to 0.001 / `mesher-angular-deflection` 0.01 /
`circle-segments` 64 gave only **560,850 -> 575,504 tris (+2.6%)** — the
sizing is dominated by the BREP topology, not the deflection tolerance.

**Conclusion**: this asset stresses IFC parsing / RAM / mmap, not GPU
triangle throughput. For triangle-count stress use `S1_Combined` (59.9 M
drawn tris) or the synthetic `stress_10m` (109 M tris); for real multi-discipline
geometry diversity use the West Riverside Hospital set (`../hospital/`).
