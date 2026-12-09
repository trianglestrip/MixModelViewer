# West Riverside Hospital — multi-discipline IFC benchmark set (2026-12-09)

Seven-discipline real hospital (8 levels architectural / 15 structural), all
IFC4, ~224 MB total. Chosen because the MEP disciplines (mech/plumb/sprinkle)
are geometrically far denser than the wall-heavy S1 models — the closest
publicly available "heavy production model" for triangle-count stress.

Source: Open IFC Model Repository (University of Auckland), donated by
Wawan Solihin, distributed unchanged via `sylvainHellin/ifc-bench` at pinned
revision `1288fc91655823a36900b7bb75a671d5fa444afd`. **License: CC BY 3.0
Unported.** Attribution: "Solihin, W. West Riverside Hospital IFC Models.
OpenIFC Model Repository, University of Auckland."

## Downloads

All via `https://huggingface.co/datasets/sylvainHellin/ifc-bench/resolve/1288fc91655823a36900b7bb75a671d5fa444afd/projects/west_riverside_hospital/<file>`

| File | Bytes | Products (published) | IfcPipeSegment | IfcDuctSegment |
|---|---:|---:|---:|---:|
| `arc_ifc4.ifc` | 80,937,122 | 15,316 | 0 | 0 |
| `mech_ifc4.ifc` | 73,047,260 | 59,215 | 3,916 | 4,816 |
| `sprinkle_ifc4.ifc` | 33,990,094 | 38,255 | 6,228 | 0 |
| `plumb_ifc4.ifc` | 23,762,808 | 26,942 | 4,308 | 0 |
| `str_ifc4.ifc` | 6,484,576 | 2,915 | 0 | 0 |
| `elec_ifc4.ifc` | 4,435,308 | 6,305 | 0 | 0 |
| `fire_ifc4.ifc` | 905,021 | 874 | 0 | 0 |

Total 149,822 products (ifcopenshell 0.9 counted). IFC2X3 counterparts of
every discipline also exist in the same HF folder but were not downloaded.

## SHA-256

```
230afa4d72a59c9ce18cdd9a7bc7c5c3e409a46078de6e14b19741b4cf92cf09  arc_ifc4.ifc
8e404c4e4c9085338383a89ae57a3a31ebe96ee406214392a1bf69a6775dcecc  elec_ifc4.ifc
f04e6fb62ad10cd78177d1d390758e912e3ad65881a184cca8ea1da07c59ae23  fire_ifc4.ifc
04a29bc312fe0b026634ad86390e8b72c1d1c1765255351f787503d3d8ce1c13  mech_ifc4.ifc
bb53f0eb8f7295e91e0fb6ec6b79a30022a2e0e248714aab6bb1a8930c4793dd  plumb_ifc4.ifc
0e30c25a77ebcd75b2fc3a6cb87dc3891bd476f60a269e36eb5e0149bcc06ea7  sprinkle_ifc4.ifc
7eed88eb21dafdc5a5950d9b1ee18df3fd00fcd376a14fd1bae80658e371975e  str_ifc4.ifc
```

## Converted FVMs & measured triangles (`--all-tiles`, default camera)

| FVM | Geom / Inst | FVM size | tris (src → inst → drawn) | depth-hash |
|---|---:|---:|---|---|
| `Hospital_arc.fvm` | 8,973 / 15,074 | 54.9 MB | 718,508 → 4,911,811 → 4,897,757 | `0xfe0195bd288635d1` |
| `Hospital_mech.fvm` | 6,814 / 19,670 | 76.8 MB | 1,046,389 → 5,733,483 → 5,355,164 | `0x8447676f2148d6f4` |
| `Hospital_sprinkle.fvm` | 3,984 / 13,490 | 36.7 MB | 470,884 → 2,643,962 → 2,469,954 | `0xf957c92518a875be` |
| `Hospital_plumb.fvm` | 1,272 / 9,121 | 16.6 MB | 200,213 → 5,840,588 → 5,280,632 | `0x8be5135c1a119121` |
| `Hospital_str.fvm` | 1,873 / 2,897 | 19.1 MB | 264,098 → 447,298 → 447,250 | `0x959e5157d74fe6ab` |
| `Hospital_elec.fvm` | 124 / 2,798 | 2.0 MB | 15,442 → 153,222 → 131,198 | `0x2b2da6108d69444f` |
| `Hospital_fire.fvm` | 6 / 867 | 0.6 MB | 4,258 → 398,698 → 382,464 | `0xfbe257b62a03cf1a` |

Sum of drawn triangles across the seven disciplines ≈ **19.1 M**
(S1_Combined remains the largest single scene at ~59.9 M drawn).

Conversion: `.venv/Scripts/python.exe tools/ifc2fvm.py <ifc> <fvm> --threads 16`
(ifcopenshell 0.9.0.post1). All seven converted and rendered clean
(`--all-tiles --benchmark 2 --frame-hash --no-hud --offscreen`, exit 0).
